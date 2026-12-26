// Estagios 1-3 do plano de migracao Vulkan (docs/VULKAN-MIGRATION-PLAN.md):
// Estagio 1 = sessao OpenXR+Vulkan com clear color, sem geometria.
// Estagio 2 = pipeline grafico minimo desenhando um quad estatico com cor
// solida (shaders GLSL -> SPIR-V embutido em build-time, ver
// native/CMakeLists.txt e native/shaders/vulkan/).
// Estagio 3 = textura de video: importa AHardwareBuffer do Rust/MediaCodec
// como VkImage via VK_ANDROID_external_memory_android_hardware_buffer,
// VkSamplerYcbcrConversion para formato YUV do MediaCodec, cache de
// VkImage equivalente ao m_eglImageCache do caminho GLES.
//
// Caminho paralelo ao GLES (vr_player_app.cpp), compilado apenas quando
// VRPLAYER_GRAPHICS_API=VULKAN (ver native/CMakeLists.txt). Nao deriva de
// OVRFW::XrApp porque o SampleXrFramework vendorizado em sdk/meta-openxr-sdk
// e GLES-only por construcao (XR_USE_GRAPHICS_API_OPENGL_ES hardcoded no seu
// proprio CMakeLists.txt) — ver secao 1-2 do plano para o levantamento
// completo. Este arquivo reimplementa do zero a fatia minima de
// sessao/swapchain/frame loop que o OVRFW normalmente esconde.

#define XR_USE_PLATFORM_ANDROID
#define XR_USE_GRAPHICS_API_VULKAN

#include <jni.h>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_android.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <android_native_app_glue.h>
#include <android/log.h>
#include <android/hardware_buffer.h>
#include <android/native_window_jni.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>
#include <math.h>
#include <unistd.h>
#include <dlfcn.h>
#include <sys/system_properties.h>
#include <android/api-level.h>
#include <android/performance_hint.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <iterator>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "vk_math.h"
#include "cylinder_hit.h"
#include "controls_pose.h"
#include "browser_pose.h"
#include "panel_pick.h"
#include "panel_visibility.h"
#include "frame_time_histogram.h"
#include "hand_tracking.h"
#include "polar_mode.h"
#include "stereo_layout_bits.h"
#include "screen_mode.h"
#include "vr_player_feedback_overlay.h"
#include "debug_stats.h"
#include "vulkan_msaa.h"
#include "screen_layout.h"
#include "bed_mode.h"
#include "controls_autohide.h"
#include "dominant_hand.h"
#include "video_layer.h"
#include "ycbcr_format.h"
#include "layer_settings.h"
#include "virtual_screen.h"
#include "simulated_input.h"

static_assert(VK_SAMPLE_COUNT_1_BIT == vrplayer::kMsaaSampleCount1 &&
                  VK_SAMPLE_COUNT_4_BIT == vrplayer::kMsaaSampleCount4,
              "VkSampleCountFlagBits must match vulkan_msaa constants");
static_assert(XR_COMPOSITION_LAYER_SETTINGS_QUALITY_SHARPENING_BIT_FB == vrplayer::kLayerSettingsQualitySharpening,
              "XrCompositionLayerSettingsFlagBitsFB must match layer_settings constants");
#include "quad.vert.h"
#include "quad.frag.h"
#include "video.vert.h"
#include "video.frag.h"
#include "video_layer.vert.h"
#include "video_layer.frag.h"
#include "ui.vert.h"
#include "ui.frag.h"
#include "stereo.vert.h"
#include "stereo.frag.h"
#include "stereo_cubemap.vert.h"
#include "stereo_cubemap.frag.h"
#include "subtitle_layout.h"
#include "environment.vert.h"
#include "environment.frag.h"
#include "particles.vert.h"
#include "particles.frag.h"
#include "environment_config.h"
#include "environment_lighting.h"
#include "skybox.vert.h"
#include "skybox.frag.h"
#include "vr_player_ambient.h"
#include "ambient_downsample.vert.h"
#include "ambient_downsample.frag.h"
#include "ambient.vert.h"
#include "ambient.frag.h"
#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_STDIO
#include "stb_image.h"
#define CGLTF_IMPLEMENTATION
#include "cgltf.h"
#undef CGLTF_IMPLEMENTATION
#include "environment_validator.h"
#include "astc_transcode.h"
#include <android/asset_manager.h>

#ifndef XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME
#define XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME "XR_FB_display_refresh_rate"
#endif

typedef XrResult (XRAPI_PTR *PFN_xrRequestDisplayRefreshRateFB)(XrSession session, float displayRefreshRate);

std::atomic<bool> g_captureRequested{false};
std::string g_capturePath;
std::mutex g_capturePathMutex;
std::string g_sessionId = "--------";
std::mutex g_sessionIdMutex;
std::atomic<float> g_debugCameraYaw{0.0f};
std::atomic<float> g_debugCameraPitch{0.0f};
std::atomic<float> g_debugCameraRoll{0.0f};
std::atomic<float> g_debugCameraX{0.0f};
std::atomic<float> g_debugCameraY{0.0f};
std::atomic<float> g_debugCameraZ{0.0f};
std::atomic<bool> g_logHeadPose{false};
// Simulated input (SIMULATE_INPUT): commands queued by the JNI thread. `engaged` stays true from the first command until
// the render loop has applied an "off", so real input costs one atomic read.
std::atomic<bool> g_simulatedInputEngaged{false};
std::mutex g_simulatedInputMutex;
std::deque<vrplayer::SimulatedInputCommand> g_simulatedInputCommands;
std::string g_customEnvironmentsDir;
std::mutex g_customEnvironmentsDirMutex;

std::string ValidateEnvironmentFileMessageKey(const char* path) {
    EnvironmentValidationReport report;
    ValidateEnvironmentFile(path, &report);
    return report.messageKey;
}

static bool IsEnvironmentImageSrgb(const cgltf_data* data, const cgltf_image* image) {
    for (size_t m = 0; m < data->materials_count; ++m) {
        const cgltf_material& mat = data->materials[m];
        const cgltf_texture* base = mat.pbr_metallic_roughness.base_color_texture.texture;
        const cgltf_texture* emissive = mat.emissive_texture.texture;
        if ((base && base->image == image) || (emissive && emissive->image == image)) return true;
    }
    return false;
}

// Writes <model>.<imageIndex>.astc next to the model for every embedded image. Returns the number written.
int TranscodeEnvironmentTexturesToAstc(const char* modelPath) {
    cgltf_options options{};
    cgltf_data* data = nullptr;
    if (cgltf_parse_file(&options, modelPath, &data) != cgltf_result_success || !data) return 0;
    int written = 0;
    if (cgltf_load_buffers(&options, data, modelPath) == cgltf_result_success) {
        for (size_t i = 0; i < data->images_count; ++i) {
            const cgltf_image& img = data->images[i];
            if (!img.buffer_view) continue;

            const bool srgb = IsEnvironmentImageSrgb(data, &img);

            int w = 0, h = 0, channels = 0;
            stbi_uc* pixels = stbi_load_from_memory(
                reinterpret_cast<const stbi_uc*>(cgltf_buffer_view_data(img.buffer_view)),
                static_cast<int>(img.buffer_view->size), &w, &h, &channels, 4);
            if (!pixels) continue;
            AstcImage astc;
            const bool ok = TranscodeRgbaToAstc6x6(pixels, static_cast<uint32_t>(w), static_cast<uint32_t>(h), srgb, &astc);
            stbi_image_free(pixels);
            if (!ok) continue;

            const std::vector<uint8_t> bytes = SerializeAstcCache(astc);
            std::ofstream out(std::string(modelPath) + "." + std::to_string(i) + ".astc", std::ios::binary);
            if (out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) ++written;
        }
    }
    cgltf_free(data);
    return written;
}

static std::string CustomEnvironmentConfigPath(const std::string& envId) {
    std::lock_guard<std::mutex> lock(g_customEnvironmentsDirMutex);
    if (g_customEnvironmentsDir.empty()) return {};
    return g_customEnvironmentsDir + "/" + envId + "/config.ini";
}

static inline std::string get_current_session_id_vk_app() {
    std::lock_guard<std::mutex> lock(g_sessionIdMutex);
    return g_sessionId;
}

#define LOGI(fmt, ...) do { \
    std::string _sId = get_current_session_id_vk_app(); \
    __android_log_print(ANDROID_LOG_INFO, "VRPlayerAppVK", "[s:%s] " fmt, _sId.c_str(), ##__VA_ARGS__); \
} while (0)

#define LOGW(fmt, ...) do { \
    std::string _sId = get_current_session_id_vk_app(); \
    __android_log_print(ANDROID_LOG_WARN, "VRPlayerAppVK", "[s:%s] " fmt, _sId.c_str(), ##__VA_ARGS__); \
} while (0)

#define LOGE(fmt, ...) do { \
    std::string _sId = get_current_session_id_vk_app(); \
    __android_log_print(ANDROID_LOG_ERROR, "VRPlayerAppVK", "[s:%s] " fmt, _sId.c_str(), ##__VA_ARGS__); \
} while (0)

// Bridge Rust: fornece o AHardwareBuffer do frame de video atual e controle de 3D mode.
extern "C" {
    extern AHardwareBuffer* get_current_video_frame_with_crop(uint64_t* crop);
    // Second screen (#48/#49): per-handle frame and sample aspect ratio, plus the decoder count for debug logs.
    extern AHardwareBuffer* get_current_video_frame_with_crop_handle(uint32_t handle, uint64_t* crop);
    extern uint64_t get_video_sample_aspect_ratio_handle(uint32_t handle);
    extern uint32_t get_video_is_hdr_handle(uint32_t handle);
    extern uint32_t playback_handle_load_failed(uint32_t handle);
    extern uint32_t get_live_playback_session_count();
    extern void get_video_progress(float* current, float* total);
    extern uint32_t get_3d_mode();
    extern uint32_t get_swap_eyes();
    extern uint32_t get_mono_view();
    extern uint32_t consume_initial_orientation(float* yaw, float* pitch, float* roll);
    // Fase 0.4 T5: Foveated Rendering — ver ApplyFoveation abaixo.
    extern uint32_t get_foveation_enabled();
    extern uint32_t get_foveation_mode();
    // Modo Ambiente: halo de luz ambiente (Vulkan-only) — ver UpdateInteraction.
    extern uint32_t get_ambient_mode_enabled();
    // Upscaling de vídeo (Vulkan MQSR / SGSR1)
    extern uint32_t get_upscaling_mode();
    extern void evaluate_upscaling_ffi(
        uint32_t mode,
        uint32_t screen_mode,
        uint32_t video_width,
        uint32_t video_height,
        uint32_t thermal_level,
        float* out_render_scale,
        float* out_sharpness,
        uint32_t* out_enable_mqsr,
        uint32_t* out_enable_sgsr
    );
    // Fase 0.4 F1/F2: Adaptive Quality Controller
    extern void quality_controller_evaluate_and_resolve(
        uint32_t thermal_level,
        float smoothed_gpu_time_ms,
        float frame_time_ms,
        float dropped_fps,
        float current_target_fps,
        uint32_t upscaling_mode,
        uint32_t screen_mode,
        uint32_t video_width,
        uint32_t video_height,
        float* out_render_scale,
        float* out_sharpness,
        uint32_t* out_enable_mqsr,
        uint32_t* out_enable_sgsr,
        uint32_t* out_foveation_level,
        float* out_foveation_vertical_offset,
        float* out_target_fps,
        uint32_t* out_quality_level,
        uint32_t* out_transition_reason
    );
    extern uint32_t quality_controller_get_level();
    extern uint32_t quality_controller_get_reason();
    extern void set_supported_refresh_rates(const float* rates, uint32_t count);
    extern void set_match_content_frame_rate(uint32_t enabled);
    // P-05: tid das 3 threads do pipeline Rust, pra registro via xrSetAndroidApplicationThreadKHR.
    // Retornam 0 enquanto a thread correspondente ainda nao subiu.
    extern int32_t get_demux_thread_tid();
    extern int32_t get_video_thread_tid();
    extern int32_t get_audio_thread_tid();
    // Fase 0.2 T14: Monitoramento Térmico (RNF-PERF-006)
    extern uint32_t get_thermal_level();
    // Rastreamento de cabeça para áudio espacial
    extern void set_head_pose_orientation(float x, float y, float z, float w);
    // Legendas (SRT / WebVTT — Fase 0.2 T9.1-T9.6)
    extern void set_subtitle_track(int32_t track_index);
    extern int32_t get_subtitle_track();
    extern void set_subtitle_offset_ms(int64_t offset_ms);
    extern int64_t get_subtitle_offset_ms();
    extern uint32_t load_external_subtitle(const char* path);
    extern uint32_t get_subtitle_track_count();
    extern uint32_t get_active_subtitle_text(char* out_buf, size_t max_len);
    // Legendas Avançadas ASS/SSA e PGS (Fase 0.3 Seção 7)
    extern bool has_active_pgs();
    extern bool get_active_pgs_info(
        uint16_t* out_x, uint16_t* out_y,
        uint16_t* out_width, uint16_t* out_height,
        uint16_t* out_screen_w, uint16_t* out_screen_h);
    extern uint64_t get_active_pgs_id();
    extern uint32_t copy_active_pgs_rgba(uint8_t* out_buf, size_t max_len);
    extern bool has_active_ass();
    extern bool get_active_ass_info(
        vrplayer::AssSubtitleInfo* out_info,
        char* out_text, size_t max_text_len,
        vrplayer::AssSpanFfi* out_spans, size_t max_spans);
    extern void start_video_playback(const char* path, float startTimeSec);
    // Estagio 6 — paridade com o caminho GLES (play-pause, teclado nativo,
    // volume, seek).
    extern void toggle_play_pause();
    extern uint32_t get_keyboard_active();
    extern float get_video_volume();
    extern void set_video_volume(float volume);
    extern void seek_video_playback(float position);
    extern uint64_t get_video_frames_decoded_count(); // debug, ver docs/DEBUGGING.md
    // Instrumentacao adicional (docs/NETWORK-IO-PERFORMANCE.md): ground
    // truth de saida do MediaCodec, frames descartados por atraso, fila
    // demux->decode e throughput de rede — ver comentario no AppState.
    extern uint64_t get_video_frames_output_count();
    extern uint64_t get_video_frames_dropped_count();
    extern uint32_t get_video_queue_depth();
    extern uint32_t get_video_presentation_pending();
    extern uint64_t get_network_bytes_read();
    // Diagnostico do gargalo de throughput (docs/NETWORK-IO-PERFORMANCE.md
    // secao 7): latencia do ULTIMO fetch de bloco completo do PrefetchReader
    // e contagem de blocos buscados/descartados — logado a 1Hz junto com
    // decFps/netMBs, ver bloco de amostragem em RenderFrame.
    extern float get_network_last_block_fetch_ms();
    extern float get_network_last_block_mibs();
    extern uint64_t get_network_blocks_fetched();
    extern uint64_t get_network_blocks_discarded();
    extern uint32_t get_last_seek_latency_ms(); // debug, ver docs/DEBUGGING.md
    // F4: coleta nova na origem — contadores que ja existiam no lado Rust mas nao tinham exposicao FFI nem campo no wire.
    extern uint64_t get_network_fetch_failures();
    extern uint32_t get_network_sequential_streak();
    extern uint32_t get_network_throttled();
    extern uint32_t get_audio_queue_depth();
    // "Buffer estilo YouTube" (ver media_logic::buffer_gate): segundos de
    // video ja bufferizados a frente do ponteiro de reproducao, alimenta o
    // indicador visual de buffer (secondaryProgress do SeekBar).
    extern float get_buffered_ahead_sec();
    extern uint64_t get_decode_error_count();
    extern uint64_t get_demux_corrupt_packet_count();
    extern uint64_t get_audio_underrun_count();
    extern uint32_t get_load_phase_demux_open_ms();
    extern uint32_t get_load_phase_decoder_ready_ms();
    extern uint32_t get_load_phase_audio_ready_ms();
    // UX de feedback (loading/play-pause), paridade com o caminho GLES —
    // ver comentario em rust/bridge/src/lib.rs sobre spawn_loading.
    extern uint32_t get_playback_is_loading();
    extern uint32_t get_playback_is_playing();
    // Overlay de feedback sobre a tela de video (ver vr_player_feedback_overlay.h):
    // sequencia nos 32 bits altos, FeedbackKind nos 32 baixos.
    extern uint64_t get_playback_feedback_event();
    extern float get_last_av_drift_ms();
    extern uint32_t get_foveation_enabled();
    extern uint32_t get_spatial_audio_mode();
    extern uint32_t get_spatial_audio_head_tracking();
    extern float get_playback_speed();
    extern uint32_t get_audio_track_count();
    extern uint32_t get_audio_track_index();
    // T-HDR: 1 se o video atual foi detectado como HDR (PQ/HLG, ver
    // media_logic::color) — usado pra escolher o pipeline de cor do shader
    // de video (tonemap HDR->SDR) e o modelo YCbCr certo.
    extern uint32_t get_video_is_hdr();
    extern uint64_t get_video_sample_aspect_ratio();
    extern void reset_process_state();
    extern void on_app_focus_lost();
    extern void on_app_focus_gained();
    // 3D .cube Color LUT
    __attribute__((weak)) int32_t load_video_lut_cube(const uint8_t* data, size_t len);
    __attribute__((weak)) void clear_video_lut();
    __attribute__((weak)) uint64_t get_video_lut_generation();
    __attribute__((weak)) int32_t copy_video_lut_rgba8(uint8_t* out_buf, size_t capacity, uint32_t* out_size);
    // Fase 0.3 Seção 2: Passthrough / Mixed Reality — estado desejado pelo
    // usuario (get_) e capacidade do runtime (set_, escrito daqui).
    extern uint32_t get_passthrough_enabled();
    extern void set_passthrough_supported(uint32_t supported);
    extern float get_passthrough_opacity();
    extern uint32_t get_passthrough_edge_rendering();
    // Suporte a Chroma Key em tempo real para vídeos 3D / 2D com Passthrough
    extern uint32_t get_chroma_key_enabled();
    extern void set_chroma_key_enabled(uint32_t enabled);
    extern uint32_t get_chroma_key_color();
    extern void set_chroma_key_color(uint32_t color);
    extern float get_chroma_key_similarity();
    extern void set_chroma_key_similarity(float sim);
    extern float get_chroma_key_smoothness();
    extern void set_chroma_key_smoothness(float smooth);
}

std::atomic<bool> g_resetScreenPositionRequested{false};
std::atomic<bool> g_bedModeEnabled{false};
std::atomic<int32_t> g_dominantHandMode{0};
std::atomic<bool> g_recenterRequested{false};
std::atomic<float> g_screenCurvature{0.0f};
std::atomic<bool> g_screenCurvatureDirty{false};
// Forced screen aspect as width << 32 | height (0 = follow the content), packed so the render thread never reads a
// width from one request with the height of another.
std::atomic<uint64_t> g_screenAspect{0};
std::atomic<bool> g_screenAspectDirty{false};
std::atomic<bool> g_setScreenTransformRequested{false};
std::atomic<float> g_requestedScreenPosX{0.0f};
std::atomic<float> g_requestedScreenPosY{1.5f};
std::atomic<float> g_requestedScreenPosZ{-2.4f};
std::atomic<float> g_requestedScreenScaleX{2.8f};
std::atomic<float> g_requestedScreenScaleY{1.575f};
std::atomic<bool> g_environmentChangeRequested{false};
char g_requestedEnvironmentId[64] = "void";
std::mutex g_environmentMutex;

// The launch intro takes over the whole scene: while set, the eye buffer is plain black (see RecordIntroBackdrop)
// and only the Home panel layer, which shows the intro, and the pointer are composited. Written by
// nativeSetIntroActive in vr_player_jni_vulkan.cpp.
std::atomic<bool> g_introActive{false};

// Preview de arrasto no seekbar renderizado sobre o quad do video
// (T-seek-ux) — escrito por nativeUpdateScrubOverlay/nativeSetScrubOverlayVisible
// em vr_player_jni_vulkan.cpp (arquivo separado do render loop aqui neste
// build Vulkan, ao contrario do caminho GLES onde JNI e render loop vivem no
// mesmo arquivo), lido a cada frame por VRPlayerApp abaixo. Definido FORA do
// namespace anonimo logo abaixo (que da linkage interna a tudo dentro dele)
// de proposito, pra ter linkage externa e cruzar a fronteira de translation unit.
std::atomic<bool> g_scrubOverlayDirty{false};
std::atomic<bool> g_scrubOverlayVisible{false};
std::vector<uint8_t> g_scrubOverlayRgba;
uint32_t g_scrubOverlayWidth = 0;
uint32_t g_scrubOverlayHeight = 0;
std::mutex g_scrubOverlayMutex;
std::atomic<bool> g_requestUiPanelVisible{false};
std::atomic<bool> g_requestUiPanelHidden{false};
std::atomic<bool> g_requestControlsPanelVisible{false};
std::atomic<bool> g_stopVideoRequested{false};
std::atomic<bool> g_newVideoSessionRequested{false};
// Second screen (#49): the JNI thread allocates/frees the player handle and bumps the generation; the render
// thread drops the screen's frames whenever the generation changes (new source, or closed).
std::atomic<uint32_t> g_secondScreenHandle{vrplayer::kInvalidPlayerHandle};
std::atomic<uint32_t> g_secondScreenGeneration{0};
std::atomic<bool> g_secondScreenTransformRequested{false};
std::atomic<float> g_requestedSecondScreenPosX{0.0f};
std::atomic<float> g_requestedSecondScreenPosY{0.0f};
std::atomic<float> g_requestedSecondScreenPosZ{0.0f};
// <= 0 asks for the default placement beside the main screen.
std::atomic<float> g_requestedSecondScreenBoundWidth{0.0f};
std::atomic<bool> g_modalPanelActive{false};
std::atomic<bool> g_modalPanelShowRequested{false};
std::atomic<bool> g_modalPanelHideRequested{false};
std::atomic<bool> g_browserCurvedGeometry{false};
std::atomic<bool> g_browserActive{false};

// Stats for Nerds docking & full stats (#99)
std::atomic<bool> g_modalDocked{false};
std::atomic<float> g_modalDockedAzimuth{38.0f};
std::atomic<bool> g_statsFullActive{false};

// Dynamic cylindrical UI geometry & input options (#100)
std::atomic<float> g_uiCylinderRadius{vrplayer::kUiCylinderRadius};
std::atomic<float> g_uiCylinderCentralAngle{vrplayer::kUiCylinderCentralAngle};
std::atomic<bool> g_byButtonAsBack{true};
std::atomic<bool> g_hoverHapticsEnabled{true};
std::atomic<bool> g_directVideoLayerEnabled{true};

// Fisheye lens field of view setting (#214)
std::atomic<int> g_fisheyeFovDegrees{DEFAULT_FISHEYE_FOV_DEGREES};

extern "C" void set_fisheye_fov(int fov) {
    if (fov == 180 || fov == 190 || fov == 200 || fov == 220) {
        g_fisheyeFovDegrees.store(fov, std::memory_order_relaxed);
    }
}

// Fase 0.3 Seção 8: Fotos 360° e 3D estéreo (T8.3, T8.4)
std::atomic<bool> g_photoDirty{false};
std::atomic<bool> g_photoActive{false};
std::vector<uint8_t> g_photoRgba;
uint32_t g_photoWidth = 0;
uint32_t g_photoHeight = 0;
uint32_t g_photoScreenMode = 0;
std::atomic<float> g_photoZoom{1.0f};
std::atomic<float> g_photoPanX{0.0f};
std::atomic<float> g_photoPanY{0.0f};
std::mutex g_photoMutex;

// Rasterized text/ASS subtitle bitmap uploaded from Kotlin Canvas (SubtitleCanvasRasterizer)
std::atomic<uint64_t> g_textSubtitleSeq{0};
std::atomic<bool> g_textSubtitleDirty{false};
std::vector<uint8_t> g_textSubtitleRgba;
uint32_t g_textSubtitleWidth = 0;
uint32_t g_textSubtitleHeight = 0;
uint64_t g_textSubtitleReadySeq = 0;
std::mutex g_textSubtitleMutex;

void ResetGlobalState() {
    g_scrubOverlayDirty.store(false);
    g_scrubOverlayVisible.store(false);
    {
        std::lock_guard<std::mutex> lock(g_scrubOverlayMutex);
        g_scrubOverlayRgba.clear();
        g_scrubOverlayWidth = 0;
        g_scrubOverlayHeight = 0;
    }
    g_textSubtitleSeq.fetch_add(1);
    g_textSubtitleDirty.store(false);
    {
        std::lock_guard<std::mutex> lock(g_textSubtitleMutex);
        g_textSubtitleRgba.clear();
        g_textSubtitleWidth = 0;
        g_textSubtitleHeight = 0;
        g_textSubtitleReadySeq = 0;
    }
    g_requestUiPanelVisible.store(false);
    g_requestUiPanelHidden.store(false);
    g_requestControlsPanelVisible.store(false);
    g_stopVideoRequested.store(false);
    g_newVideoSessionRequested.store(false);
    g_secondScreenHandle.store(vrplayer::kInvalidPlayerHandle);
    g_secondScreenGeneration.fetch_add(1);
    g_secondScreenTransformRequested.store(false);
    g_modalPanelActive.store(false);
    g_modalPanelShowRequested.store(false);
    g_modalPanelHideRequested.store(false);
    g_modalDocked.store(false);
    g_modalDockedAzimuth.store(38.0f);
    g_statsFullActive.store(false);
    g_logHeadPose.store(false);
    {
        std::lock_guard<std::mutex> lock(g_simulatedInputMutex);
        g_simulatedInputCommands.clear();
        g_simulatedInputEngaged.store(false);
    }

    g_photoDirty.store(false);
    g_photoActive.store(false);
    {
        std::lock_guard<std::mutex> lock(g_photoMutex);
        std::vector<uint8_t>().swap(g_photoRgba);  // clear() would keep the still's capacity (256 MiB at 8K)
        g_photoWidth = 0;
        g_photoHeight = 0;
        g_photoScreenMode = 0;
    }
    g_photoZoom.store(1.0f);
    g_photoPanX.store(0.0f);
    g_photoPanY.store(0.0f);
    g_fisheyeFovDegrees.store(DEFAULT_FISHEYE_FOV_DEGREES);
}

namespace {

constexpr int kEyeCount = 2;
// Limite de entradas no cache de VkImage por AHardwareBuffer. Subido para 32
// para acomodar com folga os 21-24 buffers de saida alocados pelo decodificador
// Qualcomm C2 em 1080p (Snapdragon XR2 Gen 2) e evitar eviccoes sincronas no loop
// de renderizacao OpenXR. Em 8K60, o hardware aloca apenas 6-8 buffers.
constexpr size_t kVideoImageCacheLimit = 32;
// Raio da esfera 360 (20m, mesmo do caminho GLES: kSphereRadius em vr_player_app.cpp:1604)
constexpr float kSphereRadius = 20.0f;

// Dimensoes dos VirtualDisplay/AImageReader dos paineis de UI — precisam
// bater exatamente com as constantes em
// VRActivity.dispatchVRTouch/dispatchControlsVRTouch (1024x768 e 1582x800)
// para que as coordenadas normalizadas do raycast casem com a janela Android.
constexpr uint32_t kUiTexWidth = 1920;
constexpr uint32_t kUiTexHeight = 960;
constexpr uint32_t kControlsTexWidth = 1582;
constexpr uint32_t kControlsTexHeight = 800;
constexpr uint32_t kModalTexWidth = 1024;
constexpr uint32_t kModalTexHeight = 768;
constexpr uint32_t kBrowserTexWidth = 2560;
constexpr uint32_t kBrowserTexHeight = 1440;
constexpr float kBrowserPanelScaleX = 2.4f;
constexpr float kBrowserPanelScaleY = 1.35f;
constexpr float kBrowserCylinderRadius = 2.3f;
constexpr float kBrowserCylinderCentralAngle = 1.0435f;
constexpr float kBrowserTexAspect = static_cast<float>(kBrowserTexHeight) / static_cast<float>(kBrowserTexWidth);

// Constantes cilíndricas de UI (1.6m, 80°) e Controles (1.3m, 48°)
using vrplayer::kBaseControlsPos;
using vrplayer::kBaseUiPos;
using vrplayer::kControlsCylinderCentralAngle;
using vrplayer::kControlsCylinderRadius;
using vrplayer::kControlsPitch;
using vrplayer::kUiCylinderCentralAngle;
using vrplayer::kUiCylinderRadius;

// Metricas de performance (debug, ver docs/DEBUGGING.md).
constexpr float kStutterThresholdMs = 20.0f; // ~1 vsync perdido a 90Hz
constexpr float kFreezeThresholdMs = 250.0f; // stall claro, nao so reprojection

// F5, G2: the frame time histogram buckets follow the display refresh rate, see
// frame_time_histogram.h.
using vrplayer::FrameTimeHistogramBucket;
using vrplayer::kFrameTimeHistogramBucketCount;
constexpr float kVideoStallThresholdMs = 500.0f; // decode/rede travado (ver AppState.msSinceLastVideoFrame)

// ScreenMode e helpers estao centralizados em screen_mode.h

// Parâmetros de estereo para o push constant do stereo.vert/frag e stereo_cubemap.vert/frag
struct StereoParams {
    int eyeIndex       = 0;
    int swapEyes       = 0;
    int stereoLayout   = 0; // 0=mono, 1=SBS, 2=OU
    int polar180       = 0;
    int cubemapLayout  = 0; // 0=3x2, 1=6x1, 2=EAC 3x2, 3=Cross
    int projectionType = 0; // 0=Standard Cubemap, 1=EAC
};

int get_fisheye_fov() {
    return g_fisheyeFovDegrees.load(std::memory_order_relaxed);
}

StereoParams GetStereoParams(ScreenMode mode, int eye) {
    StereoParams p;
    p.eyeIndex   = eye;
    p.swapEyes   = (int)(get_swap_eyes() != 0);
    int rawPolarMode = (mode == ScreenMode::Sphere180 || mode == ScreenMode::Vr180SBS) ? 1 :
                       (mode == ScreenMode::Fisheye190 || mode == ScreenMode::Fisheye190SBS) ? 2 : 0;
    p.polar180   = (rawPolarMode == 2) ? EncodePolar180(2, get_fisheye_fov()) : EncodePolar180(rawPolarMode);
    switch (mode) {
        case ScreenMode::SBS:
        case ScreenMode::SBSHalf:
        case ScreenMode::Sphere360SBS:
        case ScreenMode::Vr180SBS:
        case ScreenMode::Fisheye190SBS:
            p.stereoLayout = 1; // SBS
            break;
        case ScreenMode::OU:
        case ScreenMode::OUHalf:
        case ScreenMode::Sphere360OU:
            p.stereoLayout = 2; // OU
            break;
        case ScreenMode::Cubemap3x2SBS:
            p.stereoLayout = 1; // SBS
            p.cubemapLayout = 0; // 3x2
            p.projectionType = 0; // Standard Cubemap
            break;
        case ScreenMode::EAC3x2SBS:
            p.stereoLayout = 1; // SBS
            p.cubemapLayout = 2; // EAC 3x2
            p.projectionType = 1; // EAC
            break;
        case ScreenMode::Cubemap3x2:
            p.stereoLayout = 0;
            p.cubemapLayout = 0; // 3x2
            p.projectionType = 0; // Standard Cubemap
            break;
        case ScreenMode::Cubemap6x1:
            p.stereoLayout = 0;
            p.cubemapLayout = 1; // 6x1
            p.projectionType = 0; // Standard Cubemap
            break;
        case ScreenMode::EAC3x2:
            p.stereoLayout = 0;
            p.cubemapLayout = 2; // EAC 3x2
            p.projectionType = 1; // EAC
            break;
        default:
            p.stereoLayout = 0;
            break;
    }
    if (get_mono_view() != 0 && p.stereoLayout != 0) {
        p.eyeIndex = 0;
        p.swapEyes = 0;
    }
    return p;
}

// R-07: contadores de draw call e
// triangulos do frame Vulkan em construcao — resetados uma vez por frame (antes do loop de
// olhos) e somados em AppState.lastFrameDrawCallCount/lastFrameTriangleCount ao final do frame,
// para alimentar o HUD/CSV de debug. Pre-requisito citado pelo relatorio transversal da Fase 0.4
// para qualquer afirmacao de custo de GPU das projecoes Cubemap/EAC (Secao 6).
uint32_t g_frameDrawCallCount = 0;
uint64_t g_frameTriangleCount = 0;

// vertexCount aproxima triangulos como topologia triangle-strip (N-2), que e a usada pelos
// quads full-screen desta base (vkCmdDraw(cmd, 4, ...) = 1 quad = 2 triangulos).
inline void CountDrawCall(uint32_t vertexCount) {
    g_frameDrawCallCount++;
    if (vertexCount >= 3) {
        g_frameTriangleCount += (vertexCount - 2);
    }
}

// indexCount aproxima triangulos como topologia triangle-list (indexCount/3), usada pela
// geometria indexada desta base (esfera equirect/cubemap, legendas ASS/PGS).
inline void CountDrawCallIndexed(uint32_t indexCount) {
    g_frameDrawCallCount++;
    g_frameTriangleCount += (indexCount / 3);
}

void CheckXrResult(XrResult result, const char* what) {
    if (XR_FAILED(result)) {
        LOGE("OpenXR falhou em %s: %d", what, result);
        std::abort();
    }
}
#define OXR(func) CheckXrResult((func), #func)

void CheckVkResult(VkResult result, const char* what) {
    if (result != VK_SUCCESS) {
        LOGE("Vulkan falhou em %s: %d", what, result);
        std::abort();
    }
}
#define VKR(func) CheckVkResult((func), #func)

template <typename PFN>
PFN LoadXrFunction(XrInstance instance, const char* name) {
    PFN fn = nullptr;
    OXR(xrGetInstanceProcAddr(instance, name, reinterpret_cast<PFN_xrVoidFunction*>(&fn)));
    return fn;
}

// Forward declaration — struct AppState so e definida mais abaixo neste arquivo.
struct AppState;

// Geometria e estados de Ambientes Virtuais 3D (Fase 0.3 §1 / Fase 0.5 §3)
struct EnvironmentVertex {
    float pos[3];
    float normal[3];
    float color[4];
    float uv[2];
};

struct EnvironmentMaterial {
    float baseColorFactor[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    float emissiveFactor[3] = {0.0f, 0.0f, 0.0f};
    float metallicFactor = 0.0f;
    float roughnessFactor = 0.85f;
    float occlusionStrength = 1.0f;
    int32_t baseColorTexture = -1;
    int32_t ormTexture = -1;
    int32_t emissiveTexture = -1;
    bool unlit = false;
    bool doubleSided = false;
    VkDescriptorSet set = VK_NULL_HANDLE;
};

struct EnvironmentDrawRange {
    uint32_t firstIndex = 0;
    uint32_t indexCount = 0;
    int32_t materialIndex = 0;
};

struct EnvironmentTexture {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
};

enum class EnvironmentTransitionPhase {
    IDLE,
    FADING_OUT,
    LOADING_WORKER,
    GPU_SWAP,
    FADING_IN
};

struct CpuEnvironmentTexture {
    uint32_t width = 0;
    uint32_t height = 0;
    bool srgb = false;
    bool astc = false;
    std::vector<uint8_t> bytes;
};

struct CpuEnvironmentData {
    std::string envId;
    EnvironmentConfig config;
    bool hasConfig = false;
    bool hasSkybox = false;
    int skyboxWidth = 0;
    int skyboxHeight = 0;
    std::vector<uint8_t> skyboxPixels;
    bool hasMesh = false;
    std::vector<EnvironmentVertex> vertices;
    std::vector<uint32_t> indices;
    std::vector<EnvironmentMaterial> materials;
    std::vector<EnvironmentDrawRange> drawRanges;
    std::vector<CpuEnvironmentTexture> textures;
};

// Auditoria pos-reinicio (P-01/P-04/P-06):
// unico ponto que deve escrever em state.displayRefreshRate depois da sessao criada. Pede a
// taxa e SO atualiza o campo a partir de uma leitura confirmada via xrGetDisplayRefreshRateFB —
// nunca a partir do valor pedido, que pode ser rejeitado silenciosamente pelo runtime. E
// best-effort de proposito: XR_ERROR_DISPLAY_REFRESH_RATE_UNSUPPORTED_FB e um resultado valido
// do runtime, entao nao pode passar por OXR(...) (que aborta o processo em qualquer falha).
void RequestAndConfirmDisplayRefreshRate(AppState& state, float requestedHz);

// xrGetVulkanInstanceExtensionsKHR/DeviceExtensionsKHR devolvem uma unica
// string com nomes separados por espaco (convencao do KHR_vulkan_enable).
std::vector<std::string> SplitBySpace(const std::string& s) {
    std::vector<std::string> result;
    size_t start = 0;
    while (start < s.size()) {
        size_t end = s.find(' ', start);
        if (end == std::string::npos) end = s.size();
        if (end > start) result.push_back(s.substr(start, end - start));
        start = end + 1;
    }
    return result;
}

struct EyeSwapchain {
    XrSwapchain handle = XR_NULL_HANDLE;
    int32_t width = 0;
    int32_t height = 0;
    std::vector<XrSwapchainImageVulkanKHR> images;
    std::vector<VkImageView> imageViews;
    std::vector<VkFramebuffer> framebuffers;
    std::vector<VkImage> msaaColorImages;
    std::vector<VkDeviceMemory> msaaColorMemories;
    std::vector<VkImageView> msaaColorImageViews;
    std::vector<VkImage> depthImages;
    std::vector<VkDeviceMemory> depthMemories;
    std::vector<VkImageView> depthImageViews;
    bool hasFdm = false;
    std::vector<VkImage> fdmImages;
    std::vector<VkImageView> fdmImageViews;
    std::vector<VkCommandBuffer> copyCmds;
    std::vector<VkFence> copyFences;
    std::vector<AImage*> pendingImages;
};

// Representa um frame de video importado como VkImage a partir de um
// AHardwareBuffer. O ciclo de vida e: criar uma vez por buffer unico,
// manter em cache (VideoImageCache), destruir ao limpar ou ao remover
// a entrada mais antiga do cache.
struct VideoFrame {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView imageView = VK_NULL_HANDLE;
    VkDescriptorSet descriptorSet = VK_NULL_HANDLE; // alocado do pool
    uint32_t width = 0;
    uint32_t height = 0;
    // Carimbo de uso pra evicao LRU de verdade (ver AppState::videoFrameCacheClock
    // e GetOrImportVideoFrame) — a evicao anterior usava unordered_map::begin(),
    // que e um bucket arbitrario do hash, nao o mais antigo de verdade.
    uint64_t lastUsedFrame = 0;
};

using VideoImageCache = std::unordered_map<AHardwareBuffer*, VideoFrame>;

// Second video screen (#49). Its frames get their own cache, so the two decoders' buffers never evict or alias each
// other; it shares the main video's YCbCr conversion and pipeline, see UpdateSecondScreenFrame.
struct SecondScreenState {
    vrplayer::VirtualScreen screen;
    VideoImageCache imageCache;
    uint64_t frameCacheClock = 0;
    AHardwareBuffer* lastVideoBuffer = nullptr;
    VideoFrame* activeVideoFrame = nullptr;
    vrplayer::VideoCropUv videoCropUv;
    float contentAspect = vrplayer::kDefaultAspectRatio;
    // HDR transfer code of the second source, for video.frag's tone mapping (0 = SDR).
    int isHdr = 0;
    uint32_t generation = 0;
    bool unavailableNotified = false;
    // Model-view-projection of the eye being recorded; RenderFrame sets it before each eye's Record* call.
    Mat4 mvp = Mat4Identity();
    // Debug log state (docs/DEBUGGING.md): last values printed by LogMultiScreenState.
    int loggedScreens = -1;
    uint32_t loggedLiveDecoders = UINT32_MAX;
    // Window of LogSecondScreenCadence; a default start means no window is open.
    std::chrono::steady_clock::time_point cadenceWindowStart{};
    uint32_t cadenceNewFrames = 0;
};

// Last values printed by TraceInput (docs/DEBUGGING.md), so it logs transitions only.
struct InputTrace {
    vrplayer::InputSource source = vrplayer::InputSource::None;
    bool simulated = false;
    int target = 0;
    int touchedPanel = 0;
    int grabbedScreen = vrplayer::kNoScreen;
};

// Writes a crop into a push constant's `videoCrop` (vec4: offset u, v, scale u, v).
static void CopyVideoCrop(const vrplayer::VideoCropUv& crop, float (&out)[4]) {
    out[0] = crop.offsetU;
    out[1] = crop.offsetV;
    out[2] = crop.scaleU;
    out[3] = crop.scaleV;
}

// Push constants of video_layer.vert/frag.
struct VideoLayerPushConstants {
    float videoCrop[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    float uvOffset[2];
    float uvScale[2];
    float sharpness;
    float texelWidth;
    float texelHeight;
    int isHdr;
    float colorTemperature;
    float hdrLuminance;
};
static_assert(offsetof(VideoLayerPushConstants, uvOffset) == 16, "must match video_layer.vert/frag");

// Everything the conversion into the layer swapchains depends on: when it changes, the layers must be redrawn.
struct VideoLayerConversionKey {
    // A video frame serial and a photo generation count separately, so `photo` keeps them from matching.
    bool photo = false;
    uint64_t frameSerial = 0;
    AHardwareBuffer* buffer = nullptr;
    vrplayer::VideoLayerLayout layout = vrplayer::VideoLayerLayout::Mono;
    bool swapEyes = false;
    bool monoView = false;
    int isHdr = 0;
    float sharpness = 0.0f;
    float colorTemperature = 0.0f;
    float hdrLuminance = 0.0f;
    XrSwapchain chains[kEyeCount] = {};
    uint64_t lutGeneration = 0;
    bool operator==(const VideoLayerConversionKey&) const = default;
};

struct RetiredVideoLayerChain {
    EyeSwapchain chain;
    uint32_t framesLeft = 0;
};

// Direct video composition layer: see CreateVideoLayerResources.
struct VideoLayerState {
    bool available = false;
    uint32_t maxWidth = 0;
    uint32_t maxHeight = 0;
    VkRenderPass renderPass = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    // The same conversion for the photo, on its RGBA descriptor set layout.
    VkPipelineLayout photoPipelineLayout = VK_NULL_HANDLE;
    VkPipeline photoPipeline = VK_NULL_HANDLE;
    VkPipeline holePipeline = VK_NULL_HANDLE;

    // One swapchain for mono content, one per eye for stereo content.
    EyeSwapchain chains[kEyeCount];
    uint32_t chainCount = 0;
    vrplayer::VideoLayerExtent extent;
    // Full size of the source the swapchains were made for (see vrplayer::ChooseVideoLayerExtent).
    vrplayer::VideoLayerExtent fullExtent;
    // OpenXR composes the most recently released image, so a layer may only be referenced once its swapchain released one.
    bool released[kEyeCount] = {};
    bool hasConverted = false;
    VideoLayerConversionKey convertedKey;
    std::vector<RetiredVideoLayerChain> retired;
    // Size that the runtime refused, so creation is not retried every frame.
    uint32_t failedChainCount = 0;
    vrplayer::VideoLayerExtent failedExtent;
    vrplayer::VideoLayerExtent failedFullExtent;
};

// D-04: sinal de frescor por grupo de campos.
// Em vez de assumir que uma leitura e "atual" so porque foi buscada agora, rastreia a ultima
// vez que um contador MONOTONICO do grupo de fato mudou de valor — se `net_blocks_fetched`
// (por exemplo) fica parado por varias amostras, isso significa "sem dado novo ha Xms",
// independente da causa (contencao de lock no Rust ou o pipeline de fato ter parado). Sem
// isto, um valor congelado (visto na telemetria real: jitter_ms/av_drift_ms/net_last_fetch_ms
// identicos por 34 amostras seguidas) parece uma medicao atual quando nao e.
struct FreshnessTracker {
    uint64_t lastValue = 0;
    std::chrono::steady_clock::time_point lastChangeTs{};
    bool initialized = false;

    uint32_t UpdateAndGetAgeMs(uint64_t currentValue, std::chrono::steady_clock::time_point now) {
        if (!initialized || currentValue != lastValue) {
            lastValue = currentValue;
            lastChangeTs = now;
            initialized = true;
            return 0;
        }
        auto ageMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastChangeTs).count();
        return (uint32_t)std::max<int64_t>(0, ageMs);
    }
};

struct AppState {
    android_app* app = nullptr;

    XrInstance instance = XR_NULL_HANDLE;
    XrSystemId systemId = XR_NULL_SYSTEM_ID;
    XrSession session = XR_NULL_HANDLE;
    XrSpace localSpace = XR_NULL_HANDLE;
    std::array<EyeSwapchain, kEyeCount> eyes;

    // Fase 0.4 T5: Foveated Rendering (XR_FB_foveation + XR_FB_foveation_vulkan + VK_EXT_fragment_density_map).
    bool supportsFoveation = false;
    bool supportsFoveationVulkan = false;
    bool supportsFragmentDensityMap = false;
    bool supportsNonSubsampledFdmAttachments = false;
    bool useFoveationFdm = false;
    PFN_xrCreateFoveationProfileFB pfnCreateFoveationProfileFB = nullptr;
    PFN_xrDestroyFoveationProfileFB pfnDestroyFoveationProfileFB = nullptr;
    PFN_xrUpdateSwapchainFB pfnUpdateSwapchainFB = nullptr;
    XrFoveationProfileFB foveationProfile = XR_NULL_HANDLE;
    bool foveationCurrentlyApplied = false; // ultimo estado efetivamente aplicado aos swapchains

    // Fase 0.3 Seção 2: Passthrough / Mixed Reality (XR_FB_passthrough) —
    // ver SetupPassthrough / UpdatePassthrough. supportsPassthrough e
    // definido em CreateXrInstance (extensao presente no runtime) e
    // propagado pro Kotlin via set_passthrough_supported (bridge Rust).
    // passthroughActive e o estado EFETIVO da layer (resumed vs paused),
    // que UpdatePassthrough sincroniza ~1x/s com get_passthrough_enabled().
    bool supportsPassthrough = false;
    bool passthroughActive = false;
    float passthroughPollAccumMs = 0.0f;
    static constexpr float kPassthroughPollIntervalMs = 500.0f;
    PFN_xrCreatePassthroughFB pfnCreatePassthroughFB = nullptr;
    PFN_xrDestroyPassthroughFB pfnDestroyPassthroughFB = nullptr;
    PFN_xrPassthroughStartFB pfnPassthroughStartFB = nullptr;
    PFN_xrPassthroughPauseFB pfnPassthroughPauseFB = nullptr;
    PFN_xrCreatePassthroughLayerFB pfnCreatePassthroughLayerFB = nullptr;
    PFN_xrDestroyPassthroughLayerFB pfnDestroyPassthroughLayerFB = nullptr;
    PFN_xrPassthroughLayerPauseFB pfnPassthroughLayerPauseFB = nullptr;
    PFN_xrPassthroughLayerResumeFB pfnPassthroughLayerResumeFB = nullptr;
    PFN_xrPassthroughLayerSetStyleFB pfnPassthroughLayerSetStyleFB = nullptr;
    XrPassthroughFB passthrough = XR_NULL_HANDLE;
    XrPassthroughLayerFB passthroughLayer = XR_NULL_HANDLE;
    float appliedPassthroughOpacity = -1.0f;
    uint32_t appliedPassthroughEdge = 0xFFFFFFFF;

    // Fase 0.3 Seção 5: Hand Tracking (XR_EXT_hand_tracking) — ver SetupHandTracking / DestroyHandTracking
    bool supportsHandTracking = false;
    bool handTrackingEnabled = true;
    PFN_xrCreateHandTrackerEXT pfnCreateHandTrackerEXT = nullptr;
    PFN_xrDestroyHandTrackerEXT pfnDestroyHandTrackerEXT = nullptr;
    PFN_xrLocateHandJointsEXT pfnLocateHandJointsEXT = nullptr;
    XrHandTrackerEXT leftHandTracker = XR_NULL_HANDLE;
    XrHandTrackerEXT rightHandTracker = XR_NULL_HANDLE;
    vrplayer::HandTrackingFilter leftHandFilter;
    vrplayer::HandTrackingFilter rightHandFilter;
    bool handTrackingActive = false;

    // Debug-only simulated input and its log (docs/DEBUGGING.md).
    vrplayer::InputSimulator inputSimulator;
    InputTrace inputTrace;
    XrTime lastHeadPoseLogTime = 0;

    // Fase 0.2 T14 / Fase 0.4: Monitoramento Térmico e Qualidade Adaptativa (RNF-PERF-006)
    PFN_xrRequestDisplayRefreshRateFB pfnRequestDisplayRefreshRateFB = nullptr;
    // Auditoria pos-reinicio (P-01/P-06):
    // a taxa real so pode ser conhecida via enumeracao + leitura confirmada do runtime — nunca
    // assumir o valor pedido. Ver RequestAndConfirmDisplayRefreshRate().
    PFN_xrEnumerateDisplayRefreshRatesFB pfnEnumerateDisplayRefreshRatesFB = nullptr;
    PFN_xrGetDisplayRefreshRateFB pfnGetDisplayRefreshRateFB = nullptr;
    float displayRefreshRate = 90.0f;
    uint32_t qualityLevel = 1; // 0=Ultra, 1=High, 2=Medium, 3=Low, 4=Emergency
    uint32_t qualityReason = 0; // QualityTransitionReason
    uint32_t activeFoveationLevel = 0;
    float activeFoveationVerticalOffset = 0.0f;
    uint32_t foveationCurrentlyAppliedLevel = 0;
    float foveationCurrentlyAppliedOffset = 0.0f;
    uint32_t thermalLevel = 0;
    float renderResolutionScale = 1.0f;
    float thermalPollAccumMs = 0.0f;
    static constexpr float kThermalPollIntervalMs = 1000.0f;
    // P-02/P-03: o QualityController foi desenhado para amostragem ~1Hz (ver doc do
    // QualitySample em rust/media-logic/src/quality.rs) — sem este acumulador ele era avaliado
    // a ~90Hz, causando cascata de degradacao em dezenas de ms.
    float qualityPollAccumMs = 0.0f;
    static constexpr float kQualityPollIntervalMs = 1000.0f;

    // P-05: registrar as threads criticas ao runtime XR (XR_KHR_android_thread_settings).
    bool supportsAndroidThreadSettings = false;
    PFN_xrSetAndroidApplicationThreadKHR pfnSetAndroidApplicationThreadKHR = nullptr;
    // Cache do ultimo tid registrado por thread do pipeline Rust — cada novo video reinicia as
    // 3 threads (tids novos), entao o registro precisa se repetir, nao rodar so uma vez por
    // processo. 0 = ainda nao registrado nesta execucao.
    int32_t lastRegisteredDemuxTid = 0;
    int32_t lastRegisteredVideoTid = 0;
    int32_t lastRegisteredAudioTid = 0;

    VkInstance vkInstance = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT vkDebugMessenger = VK_NULL_HANDLE; // ver CreateVulkanInstanceAndDevice
    VkPhysicalDevice vkPhysicalDevice = VK_NULL_HANDLE;
    VkDevice vkDevice = VK_NULL_HANDLE;
    uint32_t vkQueueFamilyIndex = UINT32_MAX;
    VkQueue vkQueue = VK_NULL_HANDLE;
    bool supportsAnisotropy = false; // ver CreateVulkanInstanceAndDevice
    bool supportsAstc = false;       // ASTC 6x6 sampled images, see CreateVulkanInstanceAndDevice
    static constexpr uint32_t kMaxFramesInFlight = 2;
    uint32_t currentFrameIndex = 0;
    VkCommandPool vkCommandPool = VK_NULL_HANDLE;
    VkCommandBuffer commandBuffers[kMaxFramesInFlight][kEyeCount] = {};
    VkCommandBuffer videoLayerCommandBuffers[kMaxFramesInFlight] = {};
    VkFence inFlightFences[kMaxFramesInFlight] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkQueryPool queryPool = VK_NULL_HANDLE;
    // Set when a slot's command buffers are submitted, cleared when its timestamps are read. A frame can advance
    // the slot without submitting (shouldRender=false), so the fence alone doesn't say there is a new result.
    bool timestampsPending[kMaxFramesInFlight] = {};
    float timestampPeriod = 0.0f;
    float lastGpuTimeMs = 0.0f;
    float smoothedGpuTimeMs = 0.0f;
    // R-07: draw calls e triangulos do
    // ultimo frame completo (ambos os olhos), para o HUD de debug — ver g_frameDrawCallCount.
    uint32_t lastFrameDrawCallCount = 0;
    uint64_t lastFrameTriangleCount = 0;

    // Upscaling de vídeo (Vulkan MQSR / SGSR1)
    uint32_t upscalingMode = 0; // 0=Off, 1=Quality, 2=Performance, 3=Auto
    float upscalingSharpness = 0.0f;
    bool upscalingEnabled = false;
    bool supportsMqsr = false;
    bool supportsColorScaleBias = false;
    bool supportsCylinder = false;
    bool supportsEquirect2 = false;
    bool supportsPerfMetrics = false;
    // F3: XR_META_performance_metrics.
    // `supportsPerfMetrics` acima so significa que a EXTENSAO foi habilitada — o SISTEMA de
    // metricas precisa ser habilitado a parte via xrSetPerformanceMetricsStateMETA (ver
    // SetupPerformanceMetrics), ou toda query devolve XR_ERROR_VALIDATION_FAILURE.
    PFN_xrSetPerformanceMetricsStateMETA pfnSetPerformanceMetricsStateMETA = nullptr;
    PFN_xrQueryPerformanceMetricsCounterMETA pfnQueryPerformanceMetricsCounterMETA = nullptr;
    bool perfMetricsStateEnabled = false;
    // XrPath resolvidos uma vez em SetupPerformanceMetrics (xrStringToPath), reusados a cada
    // query a 1Hz — ver PollPerformanceMetrics.
    XrPath perfPathAppCpuFrametime = XR_NULL_PATH;
    XrPath perfPathAppGpuFrametime = XR_NULL_PATH;
    XrPath perfPathMotionToPhotonLatency = XR_NULL_PATH;
    XrPath perfPathCompositorCpuFrametime = XR_NULL_PATH;
    XrPath perfPathCompositorGpuFrametime = XR_NULL_PATH;
    XrPath perfPathCompositorDroppedFrameCount = XR_NULL_PATH;
    XrPath perfPathCompositorSpacewarpMode = XR_NULL_PATH;
    XrPath perfPathDeviceCpuUtilAverage = XR_NULL_PATH;
    XrPath perfPathDeviceCpuUtilWorst = XR_NULL_PATH;
    XrPath perfPathDeviceGpuUtil = XR_NULL_PATH;
    // Resultados da ultima query bem-sucedida (1Hz, ver PollPerformanceMetrics) + bitmask de
    // validade (D-04: "nao suportado" tem que ser distinto de zero — bit 0 = contador nao
    // trouxe nenhum valor valido nesta amostra, nao "o valor e zero"). Especificacao PROIBE
    // usar estes contadores para governar comportamento — diagnostico apenas, nunca entrada do QualityController.
    uint32_t perfMetricsValidMask = 0;
    float perfAppCpuFrametimeMs = 0.0f;
    float perfAppGpuFrametimeMs = 0.0f;
    float perfMotionToPhotonLatencyMs = 0.0f;
    float perfCompositorCpuFrametimeMs = 0.0f;
    float perfCompositorGpuFrametimeMs = 0.0f;
    uint32_t perfCompositorDroppedFrameCount = 0;
    uint32_t perfCompositorSpacewarpMode = 0;
    float perfDeviceCpuUtilAverage = 0.0f;
    float perfDeviceCpuUtilWorst = 0.0f;
    float perfDeviceGpuUtil = 0.0f;

    // F8: ADPF — API 33+
    // (android_get_device_api_level(), verificado em runtime; NAO e telemetria, e uma API de
    // ESCRITA: o app declara a duracao de frame alvo e reporta a real, o sistema ajusta
    // escalonamento/frequencia de CPU/GPU. Ao contrario dos contadores de XR_META_performance_
    // metrics, esta e FEITA para governar comportamento do SO — nao confundir as duas.
    APerformanceHintManager* adpfManager = nullptr;
    APerformanceHintSession* adpfSession = nullptr;
    bool supportsAdpf = false;
    float adpfLastTargetRefreshRate = 0.0f;
    // Resolvidos via dlopen/dlsym (nao chamada direta): o header declara o prototipo, mas o
    // simbolo so existe em libandroid.so a partir da API 33 — chamar direto faz o clang do NDK
    // recusar compilar com minSdk 26 (marca "unavailable"), mesmo dentro de um if() em
    // runtime. Mesmo padrao ja usado neste arquivo para funcoes de extensao OpenXR
    // (LoadXrFunction/xrGetInstanceProcAddr), so que aqui a fonte e libandroid.so via dlsym.
    using PFN_APerformanceHint_getManager = APerformanceHintManager* (*)();
    using PFN_APerformanceHint_createSession = APerformanceHintSession* (*)(APerformanceHintManager*, const pid_t*, size_t, int64_t);
    using PFN_APerformanceHint_updateTargetWorkDuration = int (*)(APerformanceHintSession*, int64_t);
    using PFN_APerformanceHint_reportActualWorkDuration = int (*)(APerformanceHintSession*, int64_t);
    PFN_APerformanceHint_getManager adpfGetManager = nullptr;
    PFN_APerformanceHint_createSession adpfCreateSession = nullptr;
    PFN_APerformanceHint_updateTargetWorkDuration adpfUpdateTargetWorkDuration = nullptr;
    PFN_APerformanceHint_reportActualWorkDuration adpfReportActualWorkDuration = nullptr;
    uint32_t videoWidth = 0;
    uint32_t videoHeight = 0;
    VkFormat swapchainFormat = VK_FORMAT_UNDEFINED;
    VkFormat depthFormat = VK_FORMAT_UNDEFINED;
    VkSampleCountFlagBits msaaSamples = VK_SAMPLE_COUNT_1_BIT;

    // Estagio 2 — pipeline do quad estatico (fallback sem frame de video).
    VkRenderPass renderPass = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkBuffer quadVertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory quadVertexMemory = VK_NULL_HANDLE;

    // Estagio 3 — pipeline de video com textura YCbCr.
    VkSamplerYcbcrConversion ycbcrConversion = VK_NULL_HANDLE;
    VkSampler videoSampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout videoDescriptorSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool videoDescriptorPool = VK_NULL_HANDLE;
    VkPipelineLayout videoPipelineLayout = VK_NULL_HANDLE;
    VkPipeline videoPipeline = VK_NULL_HANDLE;
    vrplayer::YcbcrFormatKey currentYcbcrKey{};
    bool hasYcbcrKey = false;
    VkBuffer videoVertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory videoVertexMemory = VK_NULL_HANDLE;

    // Cylindrical curved screen (Curved Cinema Screen)
    float screenCurvature = 0.0f;
    float lastGeneratedCurvature = -1.0f;
    float lastGeneratedScaleX = -1.0f;
    float lastGeneratedScaleY = -1.0f;
    VkBuffer curvedVideoVertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory curvedVideoVertexMemory = VK_NULL_HANDLE;
    uint32_t curvedVideoVertexCount = 0;

    VideoImageCache videoImageCache;
    // Relogio logico pra LRU de videoImageCache — incrementado a cada
    // acesso (hit ou insercao nova), carimbado em VideoFrame::lastUsedFrame.
    uint64_t videoFrameCacheClock = 0;
    AHardwareBuffer* lastVideoBuffer = nullptr;
    // Incremented each time a new decoded frame becomes the active one (see UpdateVideoFrame).
    uint64_t videoFrameSerial = 0;
    VideoLayerState videoLayer;
    VideoFrame* activeVideoFrame = nullptr;
    SecondScreenState second;

    // 3D .cube Color LUT texture & sampler
    uint64_t lutGeneration = 0;
    uint32_t lutSize = 0;
    VkImage lutImage = VK_NULL_HANDLE;
    VkDeviceMemory lutMemory = VK_NULL_HANDLE;
    VkImageView lutImageView = VK_NULL_HANDLE;
    VkSampler lutSampler = VK_NULL_HANDLE;

    // Estagio 4 — pipeline UI/controles (RGBA8888 normal, com alpha blending).
    // Usa AImageReader + ANativeWindow_toSurface igual ao caminho GLES.
    VkSampler uiSampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout uiDescriptorSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool uiDescriptorPool = VK_NULL_HANDLE;
    VkPipelineLayout uiPipelineLayout = VK_NULL_HANDLE;
    VkPipeline uiPipeline = VK_NULL_HANDLE;

    // Painel de file browser (kUiTexWidth x kUiTexHeight)
    AImageReader* uiImageReader = nullptr;
    VkImage uiImage = VK_NULL_HANDLE;
    VkDeviceMemory uiImageMemory = VK_NULL_HANDLE;
    VkImageView uiImageView = VK_NULL_HANDLE;
    VkDescriptorSet uiDescriptorSet = VK_NULL_HANDLE;
    float uiAlpha = 1.0f;
    bool uiHasFrame = false;
    bool prevIsPlaying = false;

    // Painel de controles (kControlsTexWidth x kControlsTexHeight)
    AImageReader* controlsImageReader = nullptr;
    VkImage controlsImage = VK_NULL_HANDLE;
    VkDeviceMemory controlsImageMemory = VK_NULL_HANDLE;
    VkImageView controlsImageView = VK_NULL_HANDLE;
    VkDescriptorSet controlsDescriptorSet = VK_NULL_HANDLE;
    float controlsAlpha = 1.0f;
    bool controlsHasFrame = false;

    // Painel Modal frontal flutuante (3o Quad, kModalTexWidth x kModalTexHeight)
    AImageReader* modalImageReader = nullptr;
    VkImage modalImage = VK_NULL_HANDLE;
    VkDeviceMemory modalImageMemory = VK_NULL_HANDLE;
    VkImageView modalImageView = VK_NULL_HANDLE;
    VkDescriptorSet modalDescriptorSet = VK_NULL_HANDLE;
    float modalAlpha = 0.0f;
    bool modalHasFrame = false;
    bool modalActive = false;
    bool modalDocked = false;
    float modalDockedAzimuth = 38.0f;
    bool statsFullActive = false;
    float uiCylinderRadius = vrplayer::kUiCylinderRadius;
    float uiCylinderCentralAngle = vrplayer::kUiCylinderCentralAngle;
    bool byButtonAsBack = true;
    bool hoverHapticsEnabled = true;

    // VR browser panel (kBrowserTexWidth x kBrowserTexHeight)
    AImageReader* browserImageReader = nullptr;
    VkImage browserImage = VK_NULL_HANDLE;
    VkDeviceMemory browserImageMemory = VK_NULL_HANDLE;
    VkImageView browserImageView = VK_NULL_HANDLE;
    VkDescriptorSet browserDescriptorSet = VK_NULL_HANDLE;
    float browserAlpha = 1.0f;
    bool browserHasFrame = false;
    bool browserActive = false;
    // Reader e swapchain do navegador so sao criados na primeira abertura (CreateBrowserPipeline).
    bool browserPipelineCreated = false;
    // Coordenadas da cena (como screenPosition), nao do mundo.
    XrVector3f browserPosition = vrplayer::kBrowserSpawnLocalPosition;
    bool browserPoseInitialized = false;
    float browserScaleX = kBrowserPanelScaleX;
    float browserScaleY = kBrowserPanelScaleY;
    bool isBrowserGrabbed = false;
    float browserGrabDistance = 2.4f;

    // R-01 & R-06: Swapchains OpenXR dedicados para composição de painéis 2D como XrCompositionLayerQuad
    struct ImportedUiHwb {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
    };
    std::unordered_map<AHardwareBuffer*, ImportedUiHwb> uiHwbCache;
    EyeSwapchain uiPanelSwapchain;
    EyeSwapchain controlsPanelSwapchain;
    EyeSwapchain modalPanelSwapchain;
    EyeSwapchain browserPanelSwapchain;
    EyeSwapchain cursorSwapchain;
    EyeSwapchain beamSwapchain;
    VkCommandBuffer uiCopyCmd = VK_NULL_HANDLE;

    // Preview de arrasto sobre o quad do video (T-seek-ux): reaproveita
    // uiPipeline/uiPipelineLayout/uiSampler (RGBA8 comum, sem YCbCr) — so
    // precisa da propria VkImage (tamanho variavel, recriada se mudar) e um
    // descriptor pool proprio (o de UI ja esta cheio com os 2 paineis
    // acima). Bytes crus chegam via nativeUpdateScrubOverlay em
    // vr_player_jni_vulkan.cpp (ver g_scrubOverlay* la).
    VkDescriptorPool scrubOverlayDescriptorPool = VK_NULL_HANDLE;
    VkImage scrubOverlayImage = VK_NULL_HANDLE;
    VkDeviceMemory scrubOverlayImageMemory = VK_NULL_HANDLE;
    VkImageView scrubOverlayImageView = VK_NULL_HANDLE;
    VkDescriptorSet scrubOverlayDescriptorSet = VK_NULL_HANDLE;
    uint32_t scrubOverlayTexWidth = 0;
    uint32_t scrubOverlayTexHeight = 0;
    bool scrubOverlayReady = false;

    // Ambientes Virtuais 3D (Fase 0.3 §1 / Fase 0.5 §3)
    VkPipeline envPipeline = VK_NULL_HANDLE;
    VkPipeline envPipelineDoubleSided = VK_NULL_HANDLE;
    VkPipelineLayout envPipelineLayout = VK_NULL_HANDLE;
    VkBuffer envVertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory envVertexMemory = VK_NULL_HANDLE;
    VkBuffer envIndexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory envIndexMemory = VK_NULL_HANDLE;
    uint32_t envIndexCount = 0;
    bool envMeshLoaded = false;
    VkSampler envTextureSampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout envSceneSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool envSceneDescriptorPool = VK_NULL_HANDLE;
    std::array<VkDescriptorSet, 2> envSceneDescriptorSet = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkBuffer envSceneUboBuffer = VK_NULL_HANDLE;
    VkDeviceMemory envSceneUboMemory = VK_NULL_HANDLE;
    void* envSceneUboMapped = nullptr;
    uint32_t envSceneUboStride = 256;
    VkImage envBlackImage = VK_NULL_HANDLE;
    VkDeviceMemory envBlackMemory = VK_NULL_HANDLE;
    VkImageView envBlackView = VK_NULL_HANDLE;
    VkDescriptorSetLayout envTextureSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool envTexturePool = VK_NULL_HANDLE;
    std::vector<EnvironmentTexture> envTextures; // [0] is the 1x1 white fallback
    std::vector<EnvironmentMaterial> envMaterials;
    std::vector<EnvironmentDrawRange> envDrawRanges;
    std::string currentEnvironmentId = "void";
    XrVector3f envSpawnOffset = {0.0f, 0.0f, 0.0f};
    float roomScreenGlowIntensity = 0.0f;

    // Transição suave de ambiente virtual (Fase 0.5 §3 T3.5 / #53)
    EnvironmentTransitionPhase envTransitionPhase = EnvironmentTransitionPhase::IDLE;
    float envTransitionAlpha = 0.0f;
    std::chrono::steady_clock::time_point envTransitionStartTime{};
    std::string envTransitionTargetId = "";
    VkPipeline envFadePipeline = VK_NULL_HANDLE;
    std::thread envWorkerThread;
    std::atomic<bool> envWorkerFinished{false};
    CpuEnvironmentData envLoadedData;
    bool introBackdropShown = false;

    // Partículas cósmicas (Fase 0.5 §3 T3.3 / #54)
    bool envParticlesEnabled = false;
    bool particlesLoaded = false;
    VkPipeline particlesPipeline = VK_NULL_HANDLE;
    VkPipelineLayout particlesPipelineLayout = VK_NULL_HANDLE;
    VkBuffer particlesVertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory particlesVertexMemory = VK_NULL_HANDLE;
    VkBuffer particlesIndexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory particlesIndexMemory = VK_NULL_HANDLE;
    uint32_t particlesIndexCount = 0;

    // Tempo de display previsto para efeitos shader animados
    double predictedDisplayTimeSeconds = 0.0;

    // Skybox Cósmico 360 (Fase 0.5 §3)
    VkSampler skyboxSampler = VK_NULL_HANDLE;
    VkPipeline skyboxPipeline = VK_NULL_HANDLE;
    VkPipelineLayout skyboxPipelineLayout = VK_NULL_HANDLE;
    VkDescriptorSetLayout skyboxDescriptorSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool skyboxDescriptorPool = VK_NULL_HANDLE;
    VkDescriptorSet skyboxDescriptorSet = VK_NULL_HANDLE;
    VkImage skyboxImage = VK_NULL_HANDLE;
    VkDeviceMemory skyboxImageMemory = VK_NULL_HANDLE;
    VkImageView skyboxImageView = VK_NULL_HANDLE;
    bool skyboxLoaded = false;

    // Modo Ambiente: halo de luz atras da tela derivado da
    // cor do frame (bias lighting). So caminho Vulkan, so ambiente Void
    // (ver DrawAmbientHalo). Alvo offscreen 32x18 com ping-pong (2 imagens)
    // pra suavizacao temporal por-textura: o passe de reducao (F2) le a
    // imagem "anterior" (a que NAO esta escrevendo) e mistura com a nova
    // media antes de escrever na "atual" — evita flash de tela cheia num
    // corte de cena sem precisar reduzir a cor a um
    // unico RGB (o halo mantem uma leve variacao espacial). Reusa
    // state.uiSampler/uiDescriptorSetLayout (mesmo shape: sampler2D RGBA
    // linear/clamp) — so precisa do proprio descriptor pool, no molde de
    // scrubOverlayDescriptorPool acima (o pool de UI ja esta cheio).
    VkRenderPass ambientRenderPass = VK_NULL_HANDLE;
    std::array<VkImage, 2> ambientImage = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    std::array<VkDeviceMemory, 2> ambientImageMemory = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    std::array<VkImageView, 2> ambientImageView = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    std::array<VkFramebuffer, 2> ambientFramebuffer = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkDescriptorPool ambientDescriptorPool = VK_NULL_HANDLE;
    std::array<VkDescriptorSet, 2> ambientDescriptorSet = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    // Indice (0 ou 1) da imagem com o resultado valido mais recente —
    // DrawAmbientHalo sempre amostra esta; RecordAmbientDownsample escreve
    // na OUTRA e so entao inverte este indice.
    int ambientDisplayIndex = 0;
    VkPipelineLayout ambientDownsamplePipelineLayout = VK_NULL_HANDLE;
    VkPipeline ambientDownsamplePipeline = VK_NULL_HANDLE;
    VkPipelineLayout ambientHaloPipelineLayout = VK_NULL_HANDLE;
    VkPipeline ambientHaloPipeline = VK_NULL_HANDLE;
    // Intensidade suavizada (MoveTowards em UpdateInteraction, vr_player_input_vulkan.h)
    // — converge pra 0 quando qualquer gate falha (sphere/cubemap, termico,
    // sem frame, fora do Void, Passthrough ativo) e pra kAmbientMaxIntensity
    // quando todos passam. Zero custo extra: RecordAmbientDownsample e
    // DrawAmbientHalo pulam o trabalho inteiro quando <= 0.
    float ambientIntensity = 0.0f;
    // Decimacao (2.3 do relatorio): o passe de reducao so roda 1 a cada
    // kAmbientDecimationFrames frames — a cor de ambiente nao precisa de
    // 90Hz pra parecer estavel.
    uint32_t ambientFrameCounter = 0;
    // Tempo real decorrido (nao numero de frames) desde a ultima execucao
    // do passe de reducao — o blend de suavizacao usa isso em vez de um
    // fator fixo por atualizacao, pra manter a mesma constante de tempo
    // independente de variacao de framerate/decimacao.
    std::chrono::steady_clock::time_point ambientLastUpdateTs{};
    bool ambientLastUpdateValid = false;

    // OpenXR Actions
    // xrAttachSessionActionSets so pode ser chamada 1x por XrSession (spec) —
    // XR_SESSION_STATE_READY dispara de novo toda vez que o app reganha foco
    // (headset recolocado, voltar do menu do Oculus), nao so no primeiro
    // start. Sem essa flag, a segunda chamada retorna
    // XR_ERROR_ACTIONSETS_ALREADY_ATTACHED e o OXR() aborta o processo.
    bool actionSetsAttached = false;
    XrActionSet actionSet = XR_NULL_HANDLE;
    XrAction aimAction = XR_NULL_HANDLE;
    XrAction triggerAction = XR_NULL_HANDLE;
    std::array<XrSpace, 2> aimSpaces = {XR_NULL_HANDLE, XR_NULL_HANDLE};
    // Paridade com o caminho GLES (Estagio 6): A/X = play-pause, B/Y = toggle
    // do painel Home, Menu = toggle/long-press-recenter, thumbstick =
    // mover/redimensionar tela + seek/volume, squeeze = modificador de
    // redimensionar, haptic = feedback de hover/click.
    XrAction aButtonAction = XR_NULL_HANDLE;    // .../right/input/a/click
    XrAction xButtonAction = XR_NULL_HANDLE;    // .../left/input/x/click
    XrAction bButtonAction = XR_NULL_HANDLE;    // .../right/input/b/click
    XrAction yButtonAction = XR_NULL_HANDLE;    // .../left/input/y/click
    XrAction menuAction = XR_NULL_HANDLE;       // .../left/input/menu/click
    XrAction thumbstickAction = XR_NULL_HANDLE; // vector2f, ambas as maos
    XrAction squeezeAction = XR_NULL_HANDLE;    // float, .../right/input/squeeze/value
    XrAction hapticAction = XR_NULL_HANDLE;     // vibration output, ambas as maos

    // UI Interaction state
    bool isTouchDown = false;
    int activePanel = 0; // 0=none, 1=UI, 2=controls
    XrVector3f lastRayOrigin = {0,0,0};
    XrVector3f lastRayDir = {0,0,-1};
    XrVector3f prevRayOrigin = {0,0,0};
    XrVector3f prevRayDir = {0,0,-1};
    float controllerStationaryTime = 0.0f;
    bool isControllerStationary = false;
    bool controlsExplicitlyDismissed = false;
    XrVector3f dismissRayDir = {0,0,-1};
    bool isTriggerPressed = false;
    float uiIdleTime = 0.0f;
    float controlsIdleTime = 0.0f;
    float lastUvX = 0.0f;
    float lastUvY = 0.0f;
    float lastHitDist = -1.0f;
    bool hasActiveMedia = false;
    bool mediaStoppedExplicitly = false;

    // Estagio 5 — pipeline estereo/esfera (SBS/OU/360/180 com CAS sharpening).
    // Reusa o videoDescriptorSetLayout (mesmo sampler YCbCr) mas pipeline separado.
    VkPipelineLayout stereoPipelineLayout = VK_NULL_HANDLE;
    VkPipeline stereoPipeline = VK_NULL_HANDLE;        // TRIANGLE_LIST — esfera, index draw
    VkPipeline stereoFlatPipeline = VK_NULL_HANDLE;    // TRIANGLE_STRIP — quad SBS/OU plano (4 vertices)
    VkPipeline stereoCubemapPipeline = VK_NULL_HANDLE; // TRIANGLE_LIST — esfera, cubemap/EAC sampling
    // Geometria da esfera (BuildGlobe equivalente)
    VkBuffer sphereVertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory sphereVertexMemory = VK_NULL_HANDLE;
    VkBuffer sphereIndexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory sphereIndexMemory = VK_NULL_HANDLE;
    uint32_t sphereIndexCount = 0;

    // Fisheye hemisphere geometry (#253)
    VkBuffer fisheyeVertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory fisheyeVertexMemory = VK_NULL_HANDLE;
    VkBuffer fisheyeIndexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory fisheyeIndexMemory = VK_NULL_HANDLE;
    uint32_t fisheyeIndexCount = 0;
    int fisheyeMeshFov = 0;

    // Fase 0.3 Seção 8 — Fotos 360° e Fotos 3D (T8.3, T8.4)
    VkPipelineLayout photoPipelineLayout = VK_NULL_HANDLE;
    VkPipeline photoStereoPipeline = VK_NULL_HANDLE;     // TRIANGLE_LIST — esfera 360/180
    VkPipeline photoStereoFlatPipeline = VK_NULL_HANDLE; // TRIANGLE_STRIP — quad plano SBS/OU/Flat
    VkDescriptorSetLayout photoDescriptorSetLayout = VK_NULL_HANDLE;
    VkSampler photoSampler = VK_NULL_HANDLE;
    VkDescriptorPool photoDescriptorPool = VK_NULL_HANDLE;
    VkDescriptorSet photoDescriptorSet = VK_NULL_HANDLE;
    VkImage photoImage = VK_NULL_HANDLE;
    VkDeviceMemory photoImageMemory = VK_NULL_HANDLE;
    VkImageView photoImageView = VK_NULL_HANDLE;
    bool photoTextureReady = false;
    bool photoActive = false;
    uint32_t photoTexWidth = 0;
    uint32_t photoTexHeight = 0;
    uint32_t photoMipLevels = 1;
    uint32_t photoWidth = 0;
    uint32_t photoHeight = 0;
    ScreenMode photoScreenMode = ScreenMode::Flat2D;
    // Bumped on every upload, so the direct layer converts a new photo even into an image of the same size.
    uint64_t photoGeneration = 0;

    // Estagio 5 — BeamRenderer: linha simples de laser do controller.
    VkPipelineLayout beamPipelineLayout = VK_NULL_HANDLE;
    VkPipeline beamPipeline = VK_NULL_HANDLE;
    VkBuffer beamVertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory beamVertexMemory = VK_NULL_HANDLE;
    bool beamVisible = false;
    // Endpoint do beam: origem no controller, destino no alvo/quad
    float beamStart[3] = {0, 0, 0};
    float beamEnd[3]   = {0, 0, -2};

    // Rasterized text/ASS subtitles (Android Canvas -> RGBA sRGB texture via uiPipeline)
    VkDescriptorPool textSubtitleDescriptorPool = VK_NULL_HANDLE;
    VkDescriptorSet textSubtitleDescriptorSet = VK_NULL_HANDLE;
    VkImage textSubtitleImage = VK_NULL_HANDLE;
    VkDeviceMemory textSubtitleImageMemory = VK_NULL_HANDLE;
    VkImageView textSubtitleImageView = VK_NULL_HANDLE;
    uint32_t textSubtitleTexWidth = 0;
    uint32_t textSubtitleTexHeight = 0;
    bool textSubtitleReady = false;
    bool textSubtitleVisible = false;
    std::string requestedTextSubtitleKey = "";
    std::string uploadedTextSubtitleKey = "";
    float subtitleScale = 1.0f;
    // Legendas PGS (Fase 0.3 T7.4)
    VkDescriptorPool pgsSubtitleDescriptorPool = VK_NULL_HANDLE;
    VkDescriptorSet pgsSubtitleDescriptorSet = VK_NULL_HANDLE;
    VkImage pgsSubtitleImage = VK_NULL_HANDLE;
    VkDeviceMemory pgsSubtitleImageMemory = VK_NULL_HANDLE;
    VkImageView pgsSubtitleImageView = VK_NULL_HANDLE;
    uint32_t pgsSubtitleTexWidth = 0;
    uint32_t pgsSubtitleTexHeight = 0;
    bool pgsSubtitleReady = false;
    bool pgsActiveThisFrame = false;
    vrplayer::PgsSubtitleInfo activePgsInfo{};
    uint64_t lastPgsId = 0;

    // Legendas ASS (Fase 0.3 T7.2)
    uint32_t currentAssAlignment = 2;
    bool currentAssHasPos = false;
    float currentAssPosX = 0.0f;
    float currentAssPosY = 0.0f;
    float currentAssPlayResX = 384.0f;
    float currentAssPlayResY = 288.0f;
    uint64_t lastSubtitleStartMs = 0;
    XrVector3f lazyFollowPos = {0.0f, 1.1f, -2.2f};

    // Overlay de feedback (paridade com o GLES): um unico vertex buffer com as
    // formas concatenadas, o desenho so escolhe o intervalo do kind ativo.
    VkPipeline feedbackPipeline = VK_NULL_HANDLE;
    VkBuffer feedbackVertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory feedbackVertexMemory = VK_NULL_HANDLE;
    uint32_t feedbackFirstVertex[vrplayer::kFeedbackKindCount] = {};
    uint32_t feedbackVertexCount[vrplayer::kFeedbackKindCount] = {};
    vrplayer::FeedbackKind feedbackKind = vrplayer::FeedbackKind::None;
    uint32_t feedbackSeq = 0;
    float feedbackHoldTime = 0.0f;
    float feedbackAlpha = 0.0f;

    // Estado de ScreenMode (lido do bridge Rust a cada frame)
    ScreenMode screenMode = ScreenMode::Flat2D;
    // T-HDR: detectado uma vez por load (ver get_video_is_hdr), lido a
    // cada frame junto com screenMode — usado pelo shader de video pra
    // decidir se aplica o tonemap HDR->SDR (0 = SDR, 1 = PQ, 2 = HLG).
    int isHdr = 0;

    // Estado de cena / recenter — espelha m_sceneYawOffset/m_sceneTranslationOffset
    // do caminho GLES (vr_player_app.cpp). Toda a UI/controles/tela/esfera sao
    // posicionados em coordenadas "base" e transformados por este offset no
    // momento do desenho e do hit-test (ver ComputeSceneTransforms).
    float sceneYawOffset = 0.0f;
    // Rotação inicial da esfera esférica extraída de metadados do container (MP4 prhd /
    // AVSphericalMapping). Mantida separada de sceneYawOffset para preservar a orientação
    // calibrada de cabeça do usuário no espaço Stage do OpenXR.
    float videoSphereYawOffset = 0.0f;
    XrVector3f sceneTranslationOffset = {0.0f, 0.0f, 0.0f};
    bool needsOsRecenter = false;
    // Dispara uma calibracao inicial no 1o frame com pose valida, pra cena
    // nascer na altura dos olhos sem exigir long-press manual.
    bool sceneCalibrated = false;
    bool hasBeenFocusedOnce = false;

    // Bed Mode (Reclined 3DoF playback)
    bool bedModeEnabled = false;
    XrQuaternionf sceneOrientation = {0.0f, 0.0f, 0.0f, 1.0f};
    Mat4 sceneOrientationMatrix = Mat4Identity();

    // Tela virtual ajustavel via thumbstick (Etapa 6) — posicao/escala em
    // espaco "base" (antes do offset de cena acima).
    XrVector3f screenPosition = {0.0f, 1.5f, -2.4f};
    float screenScaleX = 2.8f;
    float screenScaleY = 1.575f;
    XrVector3f defaultScreenPosition = {0.0f, 1.5f, -2.4f};
    float defaultScreenScaleX = 2.8f;
    float defaultScreenScaleY = 1.575f;
    float baseScaleX = 2.8f;
    float baseScaleY = 1.575f;
    uint32_t lastAspectVideoWidth = 0;
    uint32_t lastAspectVideoHeight = 0;
    ScreenMode lastAspectScreenMode = ScreenMode::Flat2D;
    uint64_t lastAspectSarPacked = 0;
    vrplayer::SampleAspectRatio videoSar;
    // Visible area of the active frame; videoWidth/videoHeight are its size, not the buffer's (#176).
    vrplayer::VideoCropRect videoCrop;
    vrplayer::VideoCropUv videoCropUv;
    vrplayer::ScreenAspect screenAspect;
    bool userCustomScreenScale = false;
    // Width of the user-chosen 16:9 bounding box; screenScaleX/Y are the content fitted inside it.
    float userScreenBoundWidth = 2.8f;

    // Fase 0.3 Seção 2: Grab & Drag da tela virtual (T2.5)
    bool isScreenGrabbed = false;
    // Screen the grip moves/resizes (vrplayer::kMainScreenIndex or kSecondScreenIndex), set when the grab starts.
    int grabbedScreen = vrplayer::kMainScreenIndex;
    // Whether a hand's pinch started the grab, rather than a controller's grip.
    bool screenGrabbedByHand = false;
    float grabDistance = 2.0f;
    XrVector3f screenGrabOffsetBase = {0.0f, 0.0f, 0.0f};
    bool isHoveringScreen = false;
    bool isHoveringSecondScreen = false;

    // Menu long-press = recenter manual (Etapa 6)
    float menuHoldTime = 0.0f;
    bool recenterFiredThisHold = false;
    bool prevMenu = false;
    bool prevA = false;
    bool prevX = false;
    bool prevB = false;
    bool prevY = false;

    // true so apos um xrLocateSpace valido — evita desenhar o laser antes de
    // qualquer controle ter sido rastreado (lastRayDir comeca com z=-1, que
    // sempre passaria num teste ingenuo de "controle detectado").
    bool hasRay = false;
    int lastHoverPanel = 0; // pra so disparar haptic de hover-enter uma vez

    // Seek/progresso (Etapa 6) — mesmo throttle do caminho GLES (T2.6:
    // seek() e uma operacao pesada, updateMediaProgress nao precisa rodar a 60fps).
    int frameCount = 0;
    float seekRepeatCooldown = 0.0f;
    float lastKnownProgressCurrent = 0.0f;
    float lastKnownProgressTotal = 0.0f;

    // XrTime (ns) do frame anterior — usado pra derivar um "DeltaSeconds"
    // equivalente ao do OVRFW (que so existe no caminho GLES).
    XrTime lastPredictedDisplayTime = 0;

    // Cursor/reticulo no ponto de acerto (Estagio 6) — desenhado por DrawUiQuads.
    bool cursorDotVisible = false;
    XrVector3f cursorDotPos = {0.0f, 0.0f, 0.0f};

    // Performance metrics (debug, see docs/DEBUGGING.md), measured as the delta between
    // consecutive predictedDisplayTime values from xrWaitFrame: a frame the app delivers late
    // pushes the next predicted display time out by whole display periods. Reset per video
    // in UpdateVideoFrame; the READY handler clears lastPredictedDisplayTime so a session
    // pause is not counted as one long frame.
    float smoothedFps = 0.0f;
    float lastFrameMs = 0.0f;
    int stutterCount = 0;
    int freezeCount = 0;
    // F5 G2: contagens cumulativas por bucket (ver frame_time_histogram.h) — acumulado a
    // cada frame no proprio loop de render, exportado no wire so a 10Hz do HUD.
    uint32_t frameTimeHistogram[kFrameTimeHistogramBucketCount] = {};

    // Metrica SEPARADA das acima: fps/stutter/freeze medem o LOOP DE
    // RENDER, nao o video em si — o loop pode rodar liso redesenhando o
    // MESMO frame repetido se o decode travar (rede lenta, MediaCodec
    // atrasado). Tempo desde a ULTIMA vez que o AHardwareBuffer de video
    // mudou de fato (ver UpdateVideoFrame, onde isso zera). Alto com o
    // video "ativo" (nao pausado pelo usuario) = problema no pipeline de
    // decode/rede, nao na renderizacao.
    float msSinceLastVideoFrame = 0.0f;
    bool videoStallLogged = false;

    // D-02: contador cumulativo de episodios
    // de stall de video JA CONCLUIDOS (msSinceLastVideoFrame excedeu kVideoStallThresholdMs e
    // um novo frame chegou depois). Distinto de stutterCount/freezeCount acima, que medem o
    // LOOP DE RENDER — um stall de video pode ficar invisivel atras de um loop "saudavel" a
    // 90fps redesenhando o ultimo frame (ver UpdateVideoFrame, onde isto incrementa).
    uint32_t videoStallCount = 0;

    // D-04: frescor por grupo — video usa state.lastDecodedFrameCount (contador monotonico
    // do lado Rust, ja buscado a 1Hz pelo poll de decodedFps abaixo); rede usa
    // stats.netBlocksFetched (buscado a cada populate do HUD, ver vr_player_input_vulkan.h).
    FreshnessTracker videoFreshness;
    FreshnessTracker networkFreshness;

    // Judder de video: msSinceLastVideoFrame (acima) so mostra o gap ATUAL,
    // amostrado no HUD a ~10Hz — um video pode nunca passar de, digamos,
    // 200ms e ainda assim ter cadencia irregular (20/20/90/20/90ms...), que
    // E percebido como falta de fluidez mesmo sem nenhuma amostra isolada
    // ser alarmante. Historico circular dos ultimos N gaps (cada "gap" =
    // quanto tempo o frame anterior ficou parado na tela) pra computar taxa
    // de entrega real (videoFps, difere de FPS de renderizacao) e amplitude
    // de variacao (videoJitterMs, max-min da janela) — ver PushVideoGapSample.
    static constexpr int kVideoGapHistorySize = 30;
    float videoGapHistory[kVideoGapHistorySize] = {};
    int videoGapHistoryCount = 0;
    int videoGapHistoryIndex = 0;
    float videoFps = 0.0f;
    float videoJitterMs = 0.0f;

    // Decode real (ground truth do lado Rust, ver TextureOutput::frames_decoded)
    // vs. videoFps acima (o que o C++ CONSEGUE OBSERVAR via polling). Se os
    // dois divergirem, o gargalo esta no consumo (import/cache Vulkan, taxa
    // de polling), nao no decode em si. Amostrado a ~1Hz (nao a cada frame —
    // contagem de decode e uma taxa baixa, nao precisa de mais resolucao).
    static constexpr float kDecodedFpsPollIntervalMs = 1000.0f;
    float decodedFpsPollAccumMs = 0.0f;
    uint64_t lastDecodedFrameCount = 0;
    float decodedFps = 0.0f;

    // Fase 0.4 T5: mesma cadencia ~1Hz acima, pra checar se
    // get_foveation_enabled() mudou desde a ultima vez (ApplyFoveation, ver
    // AppState.foveationCurrentlyApplied) — xrUpdateSwapchainFB nao e uma
    // operacao de frame, checar a cada frame seria desperdicio.
    static constexpr float kFoveationPollIntervalMs = 1000.0f;
    float foveationPollAccumMs = 0.0f;

    // Instrumentacao adicional desta sessao (docs/NETWORK-IO-PERFORMANCE.md),
    // amostrada na MESMA janela de 1Hz que decodedFps acima. outputFps e o
    // ground truth do MediaCodec (TODO buffer de saida, nao so os
    // renderizados como decodedFps) — a investigacao da regressao 30->10fps
    // achou que decodedFps~=videoFps NAO prova que o decode esta saudavel,
    // porque os dois ja sao filtrados pelo mesmo descarte por atraso.
    // netMBs e o throughput real do PrefetchReader da fonte de rede (0 para
    // arquivo local). videoQueueDepth e a fila demux->decode (perto de 0 de
    // forma sustentada = a rede nao esta acompanhando o consumo).
    uint64_t lastOutputFrameCount = 0;
    float outputFps = 0.0f;
    uint64_t lastDroppedFrameCount = 0;
    float droppedFps = 0.0f;
    uint64_t lastNetworkBytes = 0;
    float netMBs = 0.0f;
    uint32_t videoQueueDepth = 0;
    // T-decode-present-split: profundidade da fila local de frames
    // decodificados-mas-nao-liberados na video_thread (ver
    // get_video_presentation_pending no bridge) — debug/HUD.
    uint32_t videoPresentationPending = 0;

    bool resumed = false;
    bool sessionRunning = false;
    bool requestExit = false;
};

void RequestAndConfirmDisplayRefreshRate(AppState& state, float requestedHz) {
    if (state.pfnRequestDisplayRefreshRateFB == nullptr) {
        return;
    }
    XrResult result = state.pfnRequestDisplayRefreshRateFB(state.session, requestedHz);
    if (XR_FAILED(result)) {
        LOGW("VRPlayerAppVK: xrRequestDisplayRefreshRateFB(%.1fHz) falhou: %d", requestedHz, result);
    }
    if (state.pfnGetDisplayRefreshRateFB == nullptr) {
        // Runtime sem a funcao de leitura — nao ha como confirmar, entao nao assume o valor
        // pedido (ver P-01). state.displayRefreshRate fica com o ultimo valor confirmado.
        return;
    }
    float confirmedHz = 0.0f;
    XrResult readResult = state.pfnGetDisplayRefreshRateFB(state.session, &confirmedHz);
    if (XR_FAILED(readResult)) {
        LOGW("VRPlayerAppVK: xrGetDisplayRefreshRateFB falhou: %d", readResult);
        return;
    }
    state.displayRefreshRate = confirmedHz;
    LOGI("VRPlayerAppVK: refresh rate pedido=%.1fHz confirmado=%.1fHz", requestedHz, confirmedHz);
}

#include "vr_player_input_vulkan.h"

struct QuadPushConstants {
    Mat4 mvp;
    float color[4];
};

struct VideoPushConstants {
    Mat4  mvp;
    // Visible area of the decoded frame: UV offset (u, v) and scale (u, v), see vrplayer::ComputeVideoCropUv.
    float videoCrop[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    float sharpness;
    float hdrLuminance;
    // T-HDR: 1 se o video atual e HDR (PQ/HLG) — o fragment shader aplica
    // tonemap HDR->SDR quando isto e nao-zero, ver video.frag.
    int   isHdr;
    float texelWidth;
    float texelHeight;
    int   chromaKeyEnabled;
    uint32_t chromaColorRgb;
    float chromaSimilarity;
    float chromaSmoothness;
    float colorTemperature;
};

// Estagio 4: push constant para UI (MVP + alpha)
struct UiPushConstants {
    Mat4  mvp;
    float alpha;
    float _pad[3];
};

// Estagio 5: push constant para estereo/esfera (MVP + parametros de olho + upscaling + cubemap/EAC)
struct StereoPushConstants {
    Mat4  mvp;
    // Same as VideoPushConstants::videoCrop. Photos keep the whole texture.
    float videoCrop[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    int   layoutBits; // EncodeStereoLayoutBits
    int   polar180;
    float sharpness;
    float hdrLuminance;
    // T-HDR: mesmo significado de VideoPushConstants::isHdr, ver stereo.frag/
    // stereo_cubemap.frag. Sempre 0 no pipeline de foto (photoPipelineLayout,
    // ver ponto de uso) — nao existe decode HDR de foto estatica.
    int   isHdr;
    float texelWidth;
    float texelHeight;
    int   chromaKeyEnabled;
    uint32_t chromaColorRgb;
    float chromaSimilarity;
    float chromaSmoothness;
    float colorTemperature;
};
static_assert(sizeof(StereoPushConstants) == 128, "StereoPushConstants must be 128 bytes");
// The vec4 sits at a 16-byte offset in the shaders' push constant block; the C++ struct has no implicit padding.
static_assert(offsetof(StereoPushConstants, videoCrop) == 64 && offsetof(StereoPushConstants, layoutBits) == 80,
              "StereoPushConstants must match stereo.vert and stereo_cubemap.vert");
static_assert(offsetof(VideoPushConstants, videoCrop) == 64 && offsetof(VideoPushConstants, sharpness) == 80,
              "VideoPushConstants must match video.vert");

struct BeamPushConstants {
    Mat4  mvp;
    float color[4];
};

// XR_KHR_android_create_instance nao e usada aqui de proposito: o caminho
// GLES existente (vr_player_app.cpp / OVRFW::XrApp::GetExtensions) tambem
// nao a habilita e funciona normalmente no runtime da Meta — o loader ja
// recebe VM/Activity via xrInitializeLoaderKHR abaixo. Mantido consistente
// com o que ja esta validado neste repositorio (ver CLAUDE.md, Rule 11).
void InitializeOpenXrLoader(AppState& state) {
    auto xrInitializeLoaderKHR =
        LoadXrFunction<PFN_xrInitializeLoaderKHR>(XR_NULL_HANDLE, "xrInitializeLoaderKHR");
    if (xrInitializeLoaderKHR == nullptr) {
        LOGE("xrInitializeLoaderKHR indisponivel — runtime OpenXR ausente?");
        std::abort();
    }

    XrLoaderInitInfoAndroidKHR loaderInitInfo{XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR};
    loaderInitInfo.applicationVM = state.app->activity->vm;
    loaderInitInfo.applicationContext = state.app->activity->clazz;
    OXR(xrInitializeLoaderKHR(reinterpret_cast<XrLoaderInitInfoBaseHeaderKHR*>(&loaderInitInfo)));
}

void CreateXrInstance(AppState& state) {
    uint32_t extCount = 0;
    OXR(xrEnumerateInstanceExtensionProperties(nullptr, 0, &extCount, nullptr));
    std::vector<XrExtensionProperties> extProps(extCount, {XR_TYPE_EXTENSION_PROPERTIES});
    OXR(xrEnumerateInstanceExtensionProperties(nullptr, extCount, &extCount, extProps.data()));

    auto isExtensionSupported = [&](const char* name) {
        for (const auto& prop : extProps) {
            if (std::strcmp(prop.extensionName, name) == 0) return true;
        }
        return false;
    };

    std::vector<const char*> extensions;
    extensions.push_back(XR_KHR_VULKAN_ENABLE_EXTENSION_NAME);
    state.supportsFoveation = isExtensionSupported(XR_FB_FOVEATION_EXTENSION_NAME);
    if (state.supportsFoveation)
        extensions.push_back(XR_FB_FOVEATION_EXTENSION_NAME);
    if (isExtensionSupported(XR_FB_FOVEATION_CONFIGURATION_EXTENSION_NAME))
        extensions.push_back(XR_FB_FOVEATION_CONFIGURATION_EXTENSION_NAME);
    state.supportsFoveationVulkan = isExtensionSupported(XR_FB_FOVEATION_VULKAN_EXTENSION_NAME);
    if (state.supportsFoveationVulkan)
        extensions.push_back(XR_FB_FOVEATION_VULKAN_EXTENSION_NAME);
    LOGI("OpenXR: XR_FB_foveation %s, XR_FB_foveation_vulkan %s",
         state.supportsFoveation ? "enabled" : "not available",
         state.supportsFoveationVulkan ? "enabled" : "not available");
    if (isExtensionSupported(XR_FB_SWAPCHAIN_UPDATE_STATE_EXTENSION_NAME))
        extensions.push_back(XR_FB_SWAPCHAIN_UPDATE_STATE_EXTENSION_NAME);
    if (isExtensionSupported(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME))
        extensions.push_back(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);

    state.supportsEquirect2 = isExtensionSupported(XR_KHR_COMPOSITION_LAYER_EQUIRECT2_EXTENSION_NAME);
    if (state.supportsEquirect2) {
        extensions.push_back(XR_KHR_COMPOSITION_LAYER_EQUIRECT2_EXTENSION_NAME);
    }
    LOGI("OpenXR: XR_KHR_composition_layer_equirect2 %s", state.supportsEquirect2 ? "enabled" : "not available");

    // Cylinder composition layer (XR_KHR_composition_layer_cylinder)
    state.supportsCylinder = isExtensionSupported(XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME);
    if (state.supportsCylinder) {
        extensions.push_back(XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME);
        LOGI("OpenXR: Extensão XR_KHR_composition_layer_cylinder detectada e habilitada");
    } else {
        LOGI("OpenXR: Extensão XR_KHR_composition_layer_cylinder nao encontrada neste runtime");
    }

    // F2: Meta Quest Super Resolution (XR_FB_composition_layer_settings)
    state.supportsMqsr = isExtensionSupported(XR_FB_COMPOSITION_LAYER_SETTINGS_EXTENSION_NAME);
    if (state.supportsMqsr) {
        extensions.push_back(XR_FB_COMPOSITION_LAYER_SETTINGS_EXTENSION_NAME);
        LOGI("OpenXR: Extensão MQSR (XR_FB_composition_layer_settings) detectada e habilitada");
    } else {
        LOGI("OpenXR: Extensão MQSR nao encontrada neste runtime");
    }

    // Lets the UI panel layers actually fade (see vrplayer::ResolvePanelLayerFade).
    state.supportsColorScaleBias = isExtensionSupported(XR_KHR_COMPOSITION_LAYER_COLOR_SCALE_BIAS_EXTENSION_NAME);
    if (state.supportsColorScaleBias) {
        extensions.push_back(XR_KHR_COMPOSITION_LAYER_COLOR_SCALE_BIAS_EXTENSION_NAME);
    }
    LOGI("OpenXR: XR_KHR_composition_layer_color_scale_bias %s",
         state.supportsColorScaleBias ? "enabled" : "not available");

    // F0: Performance Metrics
    state.supportsPerfMetrics = isExtensionSupported(XR_META_PERFORMANCE_METRICS_EXTENSION_NAME);
    if (state.supportsPerfMetrics) {
        extensions.push_back(XR_META_PERFORMANCE_METRICS_EXTENSION_NAME);
        // F3: mensagem corrigida — isto so diz que a EXTENSAO foi negociada com o runtime.
        // O SISTEMA de metricas em si so liga depois de xrSetPerformanceMetricsStateMETA
        // (ver SetupPerformanceMetrics, chamado apos a sessao existir).
        LOGI("OpenXR: Extensão XR_META_performance_metrics detectada (sistema de métricas habilitado separadamente após a criação da sessão)");
    }

    // Fase 0.3 Seção 2: Passthrough / Mixed Reality (XR_FB_passthrough).
    // supportedDevices no manifest limita a quest3/quest3s, entao nao ha
    // necessidade de tratar o passthrough monocromatico do Quest 2.
    state.supportsPassthrough = isExtensionSupported(XR_FB_PASSTHROUGH_EXTENSION_NAME);
    if (state.supportsPassthrough) {
        extensions.push_back(XR_FB_PASSTHROUGH_EXTENSION_NAME);
        LOGI("OpenXR: Extensão XR_FB_passthrough detectada e habilitada");
    } else {
        LOGI("OpenXR: Extensão XR_FB_passthrough nao encontrada — passthrough desabilitado");
    }
    // Propaga a capacidade pro Kotlin (botao da UI sai de DISABLED so se true).
    set_passthrough_supported(state.supportsPassthrough ? 1u : 0u);

    // Fase 0.3 Seção 5: Hand Tracking (XR_EXT_hand_tracking) — T5.1
    state.supportsHandTracking = isExtensionSupported(XR_EXT_HAND_TRACKING_EXTENSION_NAME);
    if (state.supportsHandTracking) {
        extensions.push_back(XR_EXT_HAND_TRACKING_EXTENSION_NAME);
        LOGI("OpenXR: Extensão XR_EXT_hand_tracking detectada e habilitada");
    } else {
        LOGI("OpenXR: Extensão XR_EXT_hand_tracking nao encontrada neste runtime");
    }

    // Auditoria pos-reinicio (P-05): declara as threads do app como criticas ao runtime XR,
    // pra evitar que o escalonador do Android as coloque em nucleos pequenos entre um boot e outro.
    state.supportsAndroidThreadSettings = isExtensionSupported(XR_KHR_ANDROID_THREAD_SETTINGS_EXTENSION_NAME);
    if (state.supportsAndroidThreadSettings) {
        extensions.push_back(XR_KHR_ANDROID_THREAD_SETTINGS_EXTENSION_NAME);
        LOGI("OpenXR: Extensão XR_KHR_android_thread_settings detectada e habilitada");
    } else {
        LOGI("OpenXR: Extensão XR_KHR_android_thread_settings nao encontrada neste runtime");
    }

    // Este e o nome pelo qual o runtime OpenXR do Horizon OS conhece o app
    XrApplicationInfo appInfo{};
    std::strncpy(appInfo.applicationName, "tucaVR", XR_MAX_APPLICATION_NAME_SIZE - 1);
    appInfo.applicationVersion = 1;
    std::strncpy(appInfo.engineName, "tucaVR", XR_MAX_ENGINE_NAME_SIZE - 1);
    appInfo.engineVersion = 1;
    appInfo.apiVersion = XR_API_VERSION_1_0;

    XrInstanceCreateInfo createInfo{XR_TYPE_INSTANCE_CREATE_INFO};
    createInfo.applicationInfo = appInfo;
    createInfo.enabledExtensionCount = static_cast<uint32_t>(extensions.size());
    createInfo.enabledExtensionNames = extensions.data();

    OXR(xrCreateInstance(&createInfo, &state.instance));

    if (state.supportsHandTracking) {
        state.pfnCreateHandTrackerEXT =
            LoadXrFunction<PFN_xrCreateHandTrackerEXT>(state.instance, "xrCreateHandTrackerEXT");
        state.pfnDestroyHandTrackerEXT =
            LoadXrFunction<PFN_xrDestroyHandTrackerEXT>(state.instance, "xrDestroyHandTrackerEXT");
        state.pfnLocateHandJointsEXT =
            LoadXrFunction<PFN_xrLocateHandJointsEXT>(state.instance, "xrLocateHandJointsEXT");
        LOGI("OpenXR: Ponteiros de XR_EXT_hand_tracking carregados com sucesso");
    }
}

// Callback das Vulkan validation layers (VK_EXT_debug_utils) — ver
// docs/DEBUGGING.md. So e de fato registrado se
// VK_LAYER_KHRONOS_validation estiver disponivel (CreateVulkanInstanceAndDevice
// abaixo checa isso em runtime via vkEnumerateInstanceLayerProperties; sem
// o .so presente, isto nunca e chamado). Retornar VK_FALSE (em vez de
// VK_TRUE) e o padrao recomendado pelo spec — nao aborta a chamada Vulkan
// que disparou o alerta, so reporta.
static VKAPI_ATTR VkBool32 VKAPI_CALL VulkanValidationCallback(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT /*type*/,
    const VkDebugUtilsMessengerCallbackDataEXT* callbackData,
    void* /*userData*/) {
    if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) {
        LOGE("VkValidation: %s", callbackData->pMessage);
    } else if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) {
        LOGW("VkValidation: %s", callbackData->pMessage);
    } else {
        LOGI("VkValidation: %s", callbackData->pMessage);
    }
    return VK_FALSE;
}

// Cria VkInstance/VkDevice seguindo exatamente o que o runtime OpenXR exige
// via xrGetVulkan*KHR — nao um device "generico" escolhido pelo app, porque
// o compositor da Meta so aceita apresentar imagens de um VkPhysicalDevice
// especifico (o mesmo que ele usa internamente).
//
// Estagio 3: adiciona VK_KHR_external_memory_capabilities na instancia e
// VK_ANDROID_external_memory_android_hardware_buffer + VK_KHR_sampler_ycbcr_conversion
// no device, alem dos que o runtime exige via xrGetVulkanDeviceExtensionsKHR.
void CreateVulkanInstanceAndDevice(AppState& state) {
    auto pfnGetGraphicsRequirements = LoadXrFunction<PFN_xrGetVulkanGraphicsRequirementsKHR>(
        state.instance, "xrGetVulkanGraphicsRequirementsKHR");
    auto pfnGetInstanceExtensions = LoadXrFunction<PFN_xrGetVulkanInstanceExtensionsKHR>(
        state.instance, "xrGetVulkanInstanceExtensionsKHR");
    auto pfnGetDeviceExtensions = LoadXrFunction<PFN_xrGetVulkanDeviceExtensionsKHR>(
        state.instance, "xrGetVulkanDeviceExtensionsKHR");
    auto pfnGetGraphicsDevice = LoadXrFunction<PFN_xrGetVulkanGraphicsDeviceKHR>(
        state.instance, "xrGetVulkanGraphicsDeviceKHR");

    // Exigencia do spec: precisa ser chamada antes de criar a VkInstance,
    // mesmo que o runtime nao valide os valores no caminho legado
    // (XR_KHR_vulkan_enable, em vez de enable2).
    XrGraphicsRequirementsVulkanKHR graphicsRequirements{XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN_KHR};
    OXR(pfnGetGraphicsRequirements(state.instance, state.systemId, &graphicsRequirements));
    LOGI(
        "Vulkan exigido pelo runtime: min=%u.%u max=%u.%u",
        XR_VERSION_MAJOR(graphicsRequirements.minApiVersionSupported),
        XR_VERSION_MINOR(graphicsRequirements.minApiVersionSupported),
        XR_VERSION_MAJOR(graphicsRequirements.maxApiVersionSupported),
        XR_VERSION_MINOR(graphicsRequirements.maxApiVersionSupported));

    uint32_t instanceExtSize = 0;
    OXR(pfnGetInstanceExtensions(state.instance, state.systemId, 0, &instanceExtSize, nullptr));
    std::string instanceExtNames(instanceExtSize, '\0');
    OXR(pfnGetInstanceExtensions(
        state.instance, state.systemId, instanceExtSize, &instanceExtSize, instanceExtNames.data()));
    if (!instanceExtNames.empty() && instanceExtNames.back() == '\0') instanceExtNames.pop_back();

    std::vector<std::string> instanceExtStrings = SplitBySpace(instanceExtNames);
    // Estagio 3: VK_KHR_external_memory_capabilities e obrigatoria para
    // consultar os requisitos de memoria externa (AHardwareBuffer).
    auto contains = [](const std::vector<std::string>& vec, const char* name) {
        return std::find(vec.begin(), vec.end(), name) != vec.end();
    };
    auto addIfMissing = [&contains](std::vector<std::string>& vec, const char* name) {
        if (!contains(vec, name)) vec.emplace_back(name);
    };
    addIfMissing(instanceExtStrings, VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME);
    addIfMissing(instanceExtStrings, VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME);
    // The Quest runtime asks for this extension without the ones it depends on.
    if (contains(instanceExtStrings, VK_KHR_SURFACE_PROTECTED_CAPABILITIES_EXTENSION_NAME)) {
        addIfMissing(instanceExtStrings, VK_KHR_SURFACE_EXTENSION_NAME);
        addIfMissing(instanceExtStrings, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
    }

    std::vector<const char*> enabledLayers;
    bool hasDebugUtils = false;
#if defined(ENABLE_VK_VALIDATION_LAYERS)
    // Validation layers (opcional, ver docs/DEBUGGING.md) — habilitado apenas
    // via flag de build -PenableVulkanValidation=true.
    uint32_t layerCount = 0;
    vkEnumerateInstanceLayerProperties(&layerCount, nullptr);
    std::vector<VkLayerProperties> availableLayers(layerCount);
    vkEnumerateInstanceLayerProperties(&layerCount, availableLayers.data());
    bool hasValidationLayer = false;
    for (const auto& layer : availableLayers) {
        if (strcmp(layer.layerName, "VK_LAYER_KHRONOS_validation") == 0) {
            hasValidationLayer = true;
            break;
        }
    }

    if (hasValidationLayer) {
        enabledLayers.push_back("VK_LAYER_KHRONOS_validation");

        uint32_t extCount = 0;
        vkEnumerateInstanceExtensionProperties(nullptr, &extCount, nullptr);
        std::vector<VkExtensionProperties> availableExts(extCount);
        vkEnumerateInstanceExtensionProperties(nullptr, &extCount, availableExts.data());
        for (const auto& ext : availableExts) {
            if (strcmp(ext.extensionName, VK_EXT_DEBUG_UTILS_EXTENSION_NAME) == 0) {
                hasDebugUtils = true;
                break;
            }
        }
        if (hasDebugUtils) {
            addIfMissing(instanceExtStrings, VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        }
        LOGI("Vulkan: VK_LAYER_KHRONOS_validation encontrada, habilitando (VK_EXT_debug_utils=%s)",
            hasDebugUtils ? "sim" : "nao");
    } else {
        LOGI("Vulkan: VK_LAYER_KHRONOS_validation nao encontrada — sem validation layers (ver docs/DEBUGGING.md)");
    }
#else
    LOGI("Vulkan: Validation layers desabilitadas por configuracao de build (use -PenableVulkanValidation=true para ativar)");
#endif

    std::vector<const char*> instanceExtPtrs;
    for (const auto& s : instanceExtStrings) instanceExtPtrs.push_back(s.c_str());

    VkApplicationInfo vkAppInfo{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    // Idem: "VRPlayerVulkanStage3" era sobra do estagio 3 da migracao Vulkan.
    vkAppInfo.pApplicationName = "tucaVR";
    vkAppInfo.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
    vkAppInfo.pEngineName = "tucaVR";
    vkAppInfo.engineVersion = VK_MAKE_VERSION(1, 0, 0);
    vkAppInfo.apiVersion = VK_API_VERSION_1_1;

    // Chain de debug messenger na criacao da instancia (pra pegar mensagens
    // que ocorram durante o proprio vkCreateInstance) — recriado como
    // messenger persistente logo abaixo, apos a instancia existir, pra
    // continuar recebendo mensagens no resto da sessao.
    VkDebugUtilsMessengerCreateInfoEXT debugCreateInfo{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
    debugCreateInfo.messageSeverity =
        VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
    debugCreateInfo.messageType =
        VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
        VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
    debugCreateInfo.pfnUserCallback = VulkanValidationCallback;

    VkInstanceCreateInfo vkInstanceCreateInfo{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    vkInstanceCreateInfo.pNext = hasDebugUtils ? &debugCreateInfo : nullptr;
    vkInstanceCreateInfo.pApplicationInfo = &vkAppInfo;
    vkInstanceCreateInfo.enabledLayerCount = static_cast<uint32_t>(enabledLayers.size());
    vkInstanceCreateInfo.ppEnabledLayerNames = enabledLayers.data();
    vkInstanceCreateInfo.enabledExtensionCount = static_cast<uint32_t>(instanceExtPtrs.size());
    vkInstanceCreateInfo.ppEnabledExtensionNames = instanceExtPtrs.data();
    VKR(vkCreateInstance(&vkInstanceCreateInfo, nullptr, &state.vkInstance));

    if (hasDebugUtils) {
        auto pfnCreateDebugMessenger = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
            vkGetInstanceProcAddr(state.vkInstance, "vkCreateDebugUtilsMessengerEXT"));
        if (pfnCreateDebugMessenger) {
            VKR(pfnCreateDebugMessenger(state.vkInstance, &debugCreateInfo, nullptr, &state.vkDebugMessenger));
        }
    }

    OXR(pfnGetGraphicsDevice(state.instance, state.systemId, state.vkInstance, &state.vkPhysicalDevice));

    VkPhysicalDeviceProperties physProps{};
    vkGetPhysicalDeviceProperties(state.vkPhysicalDevice, &physProps);
    state.timestampPeriod = physProps.limits.timestampPeriod;
    LOGI("Vulkan: Dispositivo GPU '%s', timestampPeriod = %.3f ns", physProps.deviceName, state.timestampPeriod);

    uint32_t deviceExtSize = 0;
    OXR(pfnGetDeviceExtensions(state.instance, state.systemId, 0, &deviceExtSize, nullptr));
    std::string deviceExtNames(deviceExtSize, '\0');
    OXR(pfnGetDeviceExtensions(
        state.instance, state.systemId, deviceExtSize, &deviceExtSize, deviceExtNames.data()));
    if (!deviceExtNames.empty() && deviceExtNames.back() == '\0') deviceExtNames.pop_back();

    std::vector<std::string> deviceExtStrings = SplitBySpace(deviceExtNames);
    // Estagio 3: extensoes necessarias para importar AHardwareBuffer e
    // realizar conversao YCbCr. Adicionadas alem das que o runtime exige.
    addIfMissing(deviceExtStrings, VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME);
    addIfMissing(deviceExtStrings, VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME);
    addIfMissing(deviceExtStrings, VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME);
    addIfMissing(deviceExtStrings, VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME);
    addIfMissing(deviceExtStrings, VK_KHR_BIND_MEMORY_2_EXTENSION_NAME);
    addIfMissing(deviceExtStrings, VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME);

    // Fragment Density Map (VK_EXT_fragment_density_map) para foveated rendering Vulkan (T1.4 / #232).
    uint32_t devExtCount = 0;
    vkEnumerateDeviceExtensionProperties(state.vkPhysicalDevice, nullptr, &devExtCount, nullptr);
    std::vector<VkExtensionProperties> devExtProps(devExtCount);
    vkEnumerateDeviceExtensionProperties(state.vkPhysicalDevice, nullptr, &devExtCount, devExtProps.data());
    bool deviceHasFdmExt = false;
    for (const auto& ext : devExtProps) {
        if (std::strcmp(ext.extensionName, VK_EXT_FRAGMENT_DENSITY_MAP_EXTENSION_NAME) == 0) {
            deviceHasFdmExt = true;
            break;
        }
    }

    bool fdmFeatureSupported = false;
    if (deviceHasFdmExt && state.supportsFoveationVulkan) {
        auto pfnGetPhysicalDeviceFeatures2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(
            vkGetInstanceProcAddr(state.vkInstance, "vkGetPhysicalDeviceFeatures2"));
        if (!pfnGetPhysicalDeviceFeatures2) {
            pfnGetPhysicalDeviceFeatures2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(
                vkGetInstanceProcAddr(state.vkInstance, "vkGetPhysicalDeviceFeatures2KHR"));
        }
        if (pfnGetPhysicalDeviceFeatures2) {
            VkPhysicalDeviceFragmentDensityMapFeaturesEXT fdmFeaturesQuery{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_DENSITY_MAP_FEATURES_EXT};
            VkPhysicalDeviceFeatures2 features2Query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            features2Query.pNext = &fdmFeaturesQuery;
            pfnGetPhysicalDeviceFeatures2(state.vkPhysicalDevice, &features2Query);
            if (fdmFeaturesQuery.fragmentDensityMap == VK_TRUE) {
                fdmFeatureSupported = true;
                state.supportsNonSubsampledFdmAttachments =
                    fdmFeaturesQuery.fragmentDensityMapNonSubsampledImages == VK_TRUE;
            }
        }
    }

    state.supportsFragmentDensityMap = fdmFeatureSupported;
    if (state.supportsFragmentDensityMap) {
        addIfMissing(deviceExtStrings, VK_EXT_FRAGMENT_DENSITY_MAP_EXTENSION_NAME);
        LOGI("Vulkan: VK_EXT_fragment_density_map detectada e habilitada (nonSubsampledImages=%s)",
             state.supportsNonSubsampledFdmAttachments ? "true" : "false");
    } else {
        LOGI("Vulkan: VK_EXT_fragment_density_map nao disponivel ou nao suportada");
    }

    std::vector<const char*> deviceExtPtrs;
    for (const auto& s : deviceExtStrings) deviceExtPtrs.push_back(s.c_str());

    uint32_t queueFamilyCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(state.vkPhysicalDevice, &queueFamilyCount, nullptr);
    std::vector<VkQueueFamilyProperties> queueFamilies(queueFamilyCount);
    vkGetPhysicalDeviceQueueFamilyProperties(
        state.vkPhysicalDevice, &queueFamilyCount, queueFamilies.data());
    for (uint32_t i = 0; i < queueFamilyCount; i++) {
        if (queueFamilies[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            state.vkQueueFamilyIndex = i;
            break;
        }
    }
    if (state.vkQueueFamilyIndex == UINT32_MAX) {
        LOGE("Nenhuma queue family com suporte a grafico encontrada");
        std::abort();
    }

    float queuePriority = 1.0f;
    VkDeviceQueueCreateInfo queueCreateInfo{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    queueCreateInfo.queueFamilyIndex = state.vkQueueFamilyIndex;
    queueCreateInfo.queueCount = 1;
    queueCreateInfo.pQueuePriorities = &queuePriority;

    // Estagio 3: habilitar samplerYcbcrConversion via feature struct.
    VkPhysicalDeviceSamplerYcbcrConversionFeatures ycbcrFeatures{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES};
    ycbcrFeatures.samplerYcbcrConversion = VK_TRUE;

    // O sampler de UI (CreateUiPipeline) so pode pedir anisotropia se o
    // device de fato suportar — habilitar sem checar e undefined behavior
    // (validation layers acusam; sem elas, comportamento nao especificado
    // do driver). Guardado em AppState para CreateUiPipeline decidir.
    VkPhysicalDeviceFeatures supportedFeatures{};
    vkGetPhysicalDeviceFeatures(state.vkPhysicalDevice, &supportedFeatures);
    state.supportsAnisotropy = supportedFeatures.samplerAnisotropy == VK_TRUE;

    VkPhysicalDeviceFeatures enabledFeatures{};
    enabledFeatures.samplerAnisotropy = state.supportsAnisotropy ? VK_TRUE : VK_FALSE;

    state.supportsAstc = supportedFeatures.textureCompressionASTC_LDR == VK_TRUE;
    for (VkFormat astcFormat : {VK_FORMAT_ASTC_6x6_SRGB_BLOCK, VK_FORMAT_ASTC_6x6_UNORM_BLOCK}) {
        VkFormatProperties props{};
        vkGetPhysicalDeviceFormatProperties(state.vkPhysicalDevice, astcFormat, &props);
        if (!(props.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) state.supportsAstc = false;
    }
    enabledFeatures.textureCompressionASTC_LDR = state.supportsAstc ? VK_TRUE : VK_FALSE;

    VkPhysicalDeviceFragmentDensityMapFeaturesEXT enabledFdmFeatures{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_DENSITY_MAP_FEATURES_EXT};
    enabledFdmFeatures.fragmentDensityMap = VK_TRUE;
    enabledFdmFeatures.fragmentDensityMapNonSubsampledImages =
        state.supportsNonSubsampledFdmAttachments ? VK_TRUE : VK_FALSE;

    VkPhysicalDeviceFeatures2 deviceFeatures2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    deviceFeatures2.features = enabledFeatures;

    VkDeviceCreateInfo deviceCreateInfo{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    if (state.supportsFragmentDensityMap) {
        deviceFeatures2.pNext = &ycbcrFeatures;
        ycbcrFeatures.pNext = &enabledFdmFeatures;
        deviceCreateInfo.pNext = &deviceFeatures2;
        deviceCreateInfo.pEnabledFeatures = nullptr; // VUID-VkDeviceCreateInfo-pNext-00373
    } else {
        deviceCreateInfo.pNext = &ycbcrFeatures;
        deviceCreateInfo.pEnabledFeatures = &enabledFeatures;
    }
    deviceCreateInfo.queueCreateInfoCount = 1;
    deviceCreateInfo.pQueueCreateInfos = &queueCreateInfo;
    deviceCreateInfo.enabledExtensionCount = static_cast<uint32_t>(deviceExtPtrs.size());
    deviceCreateInfo.ppEnabledExtensionNames = deviceExtPtrs.data();
    VKR(vkCreateDevice(state.vkPhysicalDevice, &deviceCreateInfo, nullptr, &state.vkDevice));

    vkGetDeviceQueue(state.vkDevice, state.vkQueueFamilyIndex, 0, &state.vkQueue);
}

// Mesma preferencia STAGE-com-fallback-LOCAL que o caminho GLES usa
// (XrApp.cpp:1055-1091) — mantido para nao mudar o comportamento de
// tracking que ja foi validado no headset.
void CreateReferenceSpace(AppState& state) {
    uint32_t spaceCount = 0;
    OXR(xrEnumerateReferenceSpaces(state.session, 0, &spaceCount, nullptr));
    std::vector<XrReferenceSpaceType> spaces(spaceCount);
    OXR(xrEnumerateReferenceSpaces(state.session, spaceCount, &spaceCount, spaces.data()));

    XrReferenceSpaceType chosen = XR_REFERENCE_SPACE_TYPE_LOCAL;
    for (auto type : spaces) {
        if (type == XR_REFERENCE_SPACE_TYPE_STAGE) {
            chosen = XR_REFERENCE_SPACE_TYPE_STAGE;
            break;
        }
    }

    XrReferenceSpaceCreateInfo spaceCreateInfo{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    spaceCreateInfo.referenceSpaceType = chosen;
    spaceCreateInfo.poseInReferenceSpace.orientation.w = 1.0f;
    OXR(xrCreateReferenceSpace(state.session, &spaceCreateInfo, &state.localSpace));
}

// Um swapchain Vulkan por olho (faceCount=1, arraySize=1), espelhando a
// mesma topologia que Framebuffer.cpp usa no caminho GLES — nao um unico
// swapchain com array de 2 camadas.
// R-01: Swapchain OpenXR dedicado para composição de painéis 2D como XrCompositionLayerQuad
void CreatePanelSwapchain(AppState& state, EyeSwapchain& chain, uint32_t width, uint32_t height) {
    chain.width = static_cast<int32_t>(width);
    chain.height = static_cast<int32_t>(height);
    XrSwapchainCreateInfo pInfo{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    pInfo.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT |
                       XR_SWAPCHAIN_USAGE_SAMPLED_BIT |
                       0x00000010; // XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT
    pInfo.format = static_cast<int64_t>(state.swapchainFormat);
    pInfo.sampleCount = 1;
    pInfo.width = width;
    pInfo.height = height;
    pInfo.faceCount = 1;
    pInfo.arraySize = 1;
    pInfo.mipCount = 1;
    OXR(xrCreateSwapchain(state.session, &pInfo, &chain.handle));

    uint32_t imgCount = 0;
    OXR(xrEnumerateSwapchainImages(chain.handle, 0, &imgCount, nullptr));
    chain.images.assign(imgCount, XrSwapchainImageVulkanKHR{XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
    OXR(xrEnumerateSwapchainImages(
        chain.handle, imgCount, &imgCount,
        reinterpret_cast<XrSwapchainImageBaseHeader*>(chain.images.data())));

    chain.copyCmds.resize(imgCount, VK_NULL_HANDLE);
    chain.copyFences.resize(imgCount, VK_NULL_HANDLE);
    chain.pendingImages.assign(imgCount, nullptr);

    if (imgCount > 0 && state.vkDevice != VK_NULL_HANDLE && state.vkCommandPool != VK_NULL_HANDLE) {
        VkCommandBufferAllocateInfo cmdAlloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cmdAlloc.commandPool = state.vkCommandPool;
        cmdAlloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cmdAlloc.commandBufferCount = imgCount;
        VKR(vkAllocateCommandBuffers(state.vkDevice, &cmdAlloc, chain.copyCmds.data()));

        VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        for (uint32_t i = 0; i < imgCount; i++) {
            VKR(vkCreateFence(state.vkDevice, &fenceInfo, nullptr, &chain.copyFences[i]));
        }
    }
}

void DestroyPanelSwapchain(AppState& state, EyeSwapchain& chain) {
    if (state.vkDevice != VK_NULL_HANDLE) {
        if (!chain.copyFences.empty()) {
            vkWaitForFences(state.vkDevice, static_cast<uint32_t>(chain.copyFences.size()),
                            chain.copyFences.data(), VK_TRUE, UINT64_MAX);
            for (VkFence& fence : chain.copyFences) {
                if (fence != VK_NULL_HANDLE) {
                    vkDestroyFence(state.vkDevice, fence, nullptr);
                    fence = VK_NULL_HANDLE;
                }
            }
            chain.copyFences.clear();
        }
        if (!chain.copyCmds.empty() && state.vkCommandPool != VK_NULL_HANDLE) {
            vkFreeCommandBuffers(state.vkDevice, state.vkCommandPool,
                                 static_cast<uint32_t>(chain.copyCmds.size()), chain.copyCmds.data());
            chain.copyCmds.clear();
        }
    }
    for (AImage*& img : chain.pendingImages) {
        if (img != nullptr) {
            AImage_delete(img);
            img = nullptr;
        }
    }
    chain.pendingImages.clear();
    chain.images.clear();
    if (chain.handle != XR_NULL_HANDLE) {
        xrDestroySwapchain(chain.handle);
        chain.handle = XR_NULL_HANDLE;
    }
}

void CreateSwapchains(AppState& state) {
    uint32_t viewCount = 0;
    OXR(xrEnumerateViewConfigurationViews(
        state.instance, state.systemId, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &viewCount, nullptr));
    if (viewCount != kEyeCount) {
        LOGE("Configuracao de view inesperada: %u views (esperado %d)", viewCount, kEyeCount);
        std::abort();
    }
    std::array<XrViewConfigurationView, kEyeCount> views{};
    for (auto& v : views) v.type = XR_TYPE_VIEW_CONFIGURATION_VIEW;
    OXR(xrEnumerateViewConfigurationViews(
        state.instance, state.systemId, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, viewCount, &viewCount,
        views.data()));

    uint32_t formatCount = 0;
    OXR(xrEnumerateSwapchainFormats(state.session, 0, &formatCount, nullptr));
    std::vector<int64_t> formats(formatCount);
    OXR(xrEnumerateSwapchainFormats(state.session, formatCount, &formatCount, formats.data()));

    int64_t chosenFormat = 0;
    // R-05: xrEnumerateSwapchainFormats devolve a lista em ordem de preferência
    // do runtime (Meta lista sRGB primeiro). Preferimos formatos sRGB, caindo
    // para UNORM apenas como fallback.
    for (int64_t format : formats) {
        if (format == VK_FORMAT_R8G8B8A8_SRGB || format == VK_FORMAT_B8G8R8A8_SRGB) {
            chosenFormat = format;
            break;
        }
    }
    if (chosenFormat == 0) {
        // The video fragment shaders linearize for an sRGB attachment, so video renders too dark here.
        LOGW("No sRGB swapchain format offered by the runtime; falling back to UNORM (video will look darker)");
        for (int64_t format : formats) {
            if (format == VK_FORMAT_R8G8B8A8_UNORM || format == VK_FORMAT_B8G8R8A8_UNORM) {
                chosenFormat = format;
                break;
            }
        }
    }
    if (chosenFormat == 0) chosenFormat = formats.front();
    LOGI("Formato de swapchain escolhido: %lld", static_cast<long long>(chosenFormat));
    state.swapchainFormat = static_cast<VkFormat>(chosenFormat);

    for (int eye = 0; eye < kEyeCount; eye++) {
        EyeSwapchain& eyeChain = state.eyes[eye];
        eyeChain.width = static_cast<int32_t>(views[eye].recommendedImageRectWidth);
        eyeChain.height = static_cast<int32_t>(views[eye].recommendedImageRectHeight);

        XrSwapchainCreateInfo createInfo{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        createInfo.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT | 0x00000008; // 0x8 = XR_SWAPCHAIN_USAGE_TRANSFER_SRC_BIT (para captura de frame N4)
        createInfo.format = chosenFormat;
        createInfo.sampleCount = 1;
        createInfo.width = static_cast<uint32_t>(eyeChain.width);
        createInfo.height = static_cast<uint32_t>(eyeChain.height);
        createInfo.faceCount = 1;
        createInfo.arraySize = 1;
        createInfo.mipCount = 1;

        XrSwapchainCreateInfoFoveationFB fdmCreateInfo{XR_TYPE_SWAPCHAIN_CREATE_INFO_FOVEATION_FB};
        fdmCreateInfo.flags = XR_SWAPCHAIN_CREATE_FOVEATION_FRAGMENT_DENSITY_MAP_BIT_FB;
        const bool canUseFdm = state.supportsFoveation &&
                               state.supportsFoveationVulkan &&
                               state.supportsFragmentDensityMap;
        if (canUseFdm) {
            createInfo.next = &fdmCreateInfo;
        }

        OXR(xrCreateSwapchain(state.session, &createInfo, &eyeChain.handle));

        uint32_t imageCount = 0;
        OXR(xrEnumerateSwapchainImages(eyeChain.handle, 0, &imageCount, nullptr));
        eyeChain.images.assign(imageCount, XrSwapchainImageVulkanKHR{XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});

        std::vector<XrSwapchainImageFoveationVulkanFB> fdmSwapchainImages;
        if (canUseFdm) {
            fdmSwapchainImages.assign(
                imageCount,
                XrSwapchainImageFoveationVulkanFB{XR_TYPE_SWAPCHAIN_IMAGE_FOVEATION_VULKAN_FB});
            for (uint32_t j = 0; j < imageCount; j++) {
                eyeChain.images[j].next = &fdmSwapchainImages[j];
            }
        }

        OXR(xrEnumerateSwapchainImages(
            eyeChain.handle, imageCount, &imageCount,
            reinterpret_cast<XrSwapchainImageBaseHeader*>(eyeChain.images.data())));

        if (canUseFdm) {
            bool allImagesValid = true;
            for (uint32_t j = 0; j < imageCount; j++) {
                if (fdmSwapchainImages[j].image == VK_NULL_HANDLE) {
                    allImagesValid = false;
                    break;
                }
            }
            if (allImagesValid) {
                eyeChain.fdmImages.resize(imageCount);
                eyeChain.fdmImageViews.resize(imageCount, VK_NULL_HANDLE);
                for (uint32_t j = 0; j < imageCount; j++) {
                    eyeChain.fdmImages[j] = fdmSwapchainImages[j].image;

                    VkImageViewCreateInfo fdmViewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
                    fdmViewInfo.image = eyeChain.fdmImages[j];
                    fdmViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
                    fdmViewInfo.format = VK_FORMAT_R8G8_UNORM;
                    fdmViewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                    fdmViewInfo.subresourceRange.baseMipLevel = 0;
                    fdmViewInfo.subresourceRange.levelCount = 1;
                    fdmViewInfo.subresourceRange.baseArrayLayer = 0;
                    fdmViewInfo.subresourceRange.layerCount = 1;
                    VKR(vkCreateImageView(state.vkDevice, &fdmViewInfo, nullptr, &eyeChain.fdmImageViews[j]));
                }
                eyeChain.hasFdm = true;
                LOGI("Eye %d: Fragment density map swapchain images enumerated and views created (%u images)",
                     eye, imageCount);
            } else {
                LOGW("Eye %d: XrSwapchainImageFoveationVulkanFB had null images, FDM disabled for this eye", eye);
                eyeChain.hasFdm = false;
            }
        }
    }

    state.useFoveationFdm = (state.eyes[0].hasFdm && state.eyes[1].hasFdm);
    LOGI("Foveation: useFoveationFdm = %s (eye0=%s, eye1=%s)",
         state.useFoveationFdm ? "true" : "false",
         state.eyes[0].hasFdm ? "true" : "false",
         state.eyes[1].hasFdm ? "true" : "false");

    auto createPanelChain = [&](EyeSwapchain& chain, uint32_t width, uint32_t height) {
        CreatePanelSwapchain(state, chain, width, height);
    };

    createPanelChain(state.uiPanelSwapchain, kUiTexWidth, kUiTexHeight);
    createPanelChain(state.controlsPanelSwapchain, kControlsTexWidth, kControlsTexHeight);
    createPanelChain(state.modalPanelSwapchain, kModalTexWidth, kModalTexHeight);
    createPanelChain(state.cursorSwapchain, 64, 64);
    createPanelChain(state.beamSwapchain, 32, 128);
}

// Foveated Rendering: OpenXR XR_FB_foveation + XR_FB_foveation_vulkan combined with
// the Vulkan VK_EXT_fragment_density_map device extension.
// The OpenXR runtime allocates a 2D fragment density map (FDM) per swapchain image
// via XrSwapchainCreateInfoFoveationFB and returns it in XrSwapchainImageFoveationVulkanFB.
// This FDM is bound as an attachment to the eye render pass (VkRenderPassFragmentDensityMapCreateInfoEXT),
// directing the Adreno GPU hardware to shade peripheral fragments at reduced densities.
// Profiles are created via xrCreateFoveationProfileFB and applied to eye swapchains via
// xrUpdateSwapchainFB whenever the enabled state, mode, or quality controller level changes.
// ============================================================================
// Fase 0.3 Seção 2 — Passthrough / Mixed Reality (XR_FB_passthrough)
// ============================================================================
//
// Ciclo de vida:
//   SetupPassthrough   — 1x apos xrCreateSession: carrega PFNs, cria o
//                        XrPassthroughFB e a XrPassthroughLayerFB (ambos
//                        PAUSADOS — nao passamos IS_RUNNING_AT_CREATION_BIT).
//   UpdatePassthrough  — polling ~2x/s no RenderFrame: sincroniza o estado
//                        efetivo da layer (resume/pause) com o desejo do
//                        usuario vindo do bridge Rust (get_passthrough_enabled).
//   DestroyPassthrough — no teardown, ANTES de xrDestroySession.
//
// A composicao (inserir XrCompositionLayerPassthroughFB como layer 0 e marcar
// o projection layer com BLEND_TEXTURE_SOURCE_ALPHA) e o clear com alpha 0
// ficam no proprio RenderFrame/Record*, condicionados a state.passthroughActive.

void SetupPassthrough(AppState& state) {
    if (!state.supportsPassthrough) return;

    state.pfnCreatePassthroughFB =
        LoadXrFunction<PFN_xrCreatePassthroughFB>(state.instance, "xrCreatePassthroughFB");
    state.pfnDestroyPassthroughFB =
        LoadXrFunction<PFN_xrDestroyPassthroughFB>(state.instance, "xrDestroyPassthroughFB");
    state.pfnPassthroughStartFB =
        LoadXrFunction<PFN_xrPassthroughStartFB>(state.instance, "xrPassthroughStartFB");
    state.pfnPassthroughPauseFB =
        LoadXrFunction<PFN_xrPassthroughPauseFB>(state.instance, "xrPassthroughPauseFB");
    state.pfnCreatePassthroughLayerFB =
        LoadXrFunction<PFN_xrCreatePassthroughLayerFB>(state.instance, "xrCreatePassthroughLayerFB");
    state.pfnDestroyPassthroughLayerFB =
        LoadXrFunction<PFN_xrDestroyPassthroughLayerFB>(state.instance, "xrDestroyPassthroughLayerFB");
    state.pfnPassthroughLayerPauseFB =
        LoadXrFunction<PFN_xrPassthroughLayerPauseFB>(state.instance, "xrPassthroughLayerPauseFB");
    state.pfnPassthroughLayerResumeFB =
        LoadXrFunction<PFN_xrPassthroughLayerResumeFB>(state.instance, "xrPassthroughLayerResumeFB");
    state.pfnPassthroughLayerSetStyleFB =
        LoadXrFunction<PFN_xrPassthroughLayerSetStyleFB>(state.instance, "xrPassthroughLayerSetStyleFB");

    if (state.pfnCreatePassthroughFB == nullptr || state.pfnCreatePassthroughLayerFB == nullptr) {
        LOGE("Passthrough: ponteiros de funcao ausentes apesar da extensao — desabilitando");
        state.supportsPassthrough = false;
        set_passthrough_supported(0u);
        return;
    }

    XrPassthroughCreateInfoFB ptCreateInfo{XR_TYPE_PASSTHROUGH_CREATE_INFO_FB};
    ptCreateInfo.flags = 0; // criado pausado; xrPassthroughStartFB no toggle
    XrResult r = state.pfnCreatePassthroughFB(state.session, &ptCreateInfo, &state.passthrough);
    if (XR_FAILED(r)) {
        LOGE("Passthrough: xrCreatePassthroughFB falhou (%d) — desabilitando", r);
        state.supportsPassthrough = false;
        set_passthrough_supported(0u);
        return;
    }

    XrPassthroughLayerCreateInfoFB layerCreateInfo{XR_TYPE_PASSTHROUGH_LAYER_CREATE_INFO_FB};
    layerCreateInfo.passthrough = state.passthrough;
    layerCreateInfo.flags = 0; // idem: layer nasce pausada
    layerCreateInfo.purpose = XR_PASSTHROUGH_LAYER_PURPOSE_RECONSTRUCTION_FB;
    r = state.pfnCreatePassthroughLayerFB(state.session, &layerCreateInfo, &state.passthroughLayer);
    if (XR_FAILED(r)) {
        LOGE("Passthrough: xrCreatePassthroughLayerFB falhou (%d) — desabilitando", r);
        state.pfnDestroyPassthroughFB(state.passthrough);
        state.passthrough = XR_NULL_HANDLE;
        state.supportsPassthrough = false;
        set_passthrough_supported(0u);
        return;
    }

    state.passthroughActive = false;
    LOGI("Passthrough: XrPassthroughFB + layer criados (pausados)");
}

// F3: resolve os function pointers e os
// XrPath dos 11 contadores (per-core cpuN_utilization deliberadamente
// fora — custaria mais um campo por nucleo do XR2 Gen 2 pelo mesmo diagnostico ja coberto por
// cpu_utilization_average/worst), e habilita o SISTEMA de metricas via
// xrSetPerformanceMetricsStateMETA (distinto de so ter a extensao negociada — ver o log
// corrigido acima). Chamado uma vez, depois que a XrSession existe.
void SetupPerformanceMetrics(AppState& state) {
    if (!state.supportsPerfMetrics) return;

    state.pfnSetPerformanceMetricsStateMETA =
        LoadXrFunction<PFN_xrSetPerformanceMetricsStateMETA>(state.instance, "xrSetPerformanceMetricsStateMETA");
    state.pfnQueryPerformanceMetricsCounterMETA =
        LoadXrFunction<PFN_xrQueryPerformanceMetricsCounterMETA>(state.instance, "xrQueryPerformanceMetricsCounterMETA");

    if (state.pfnSetPerformanceMetricsStateMETA == nullptr || state.pfnQueryPerformanceMetricsCounterMETA == nullptr) {
        LOGE("PerfMetrics: falha ao resolver xrSetPerformanceMetricsStateMETA/xrQueryPerformanceMetricsCounterMETA — desabilitando");
        state.supportsPerfMetrics = false;
        return;
    }

    xrStringToPath(state.instance, "/app/cpu_frametime", &state.perfPathAppCpuFrametime);
    xrStringToPath(state.instance, "/app/gpu_frametime", &state.perfPathAppGpuFrametime);
    xrStringToPath(state.instance, "/app/motion_to_photon_latency", &state.perfPathMotionToPhotonLatency);
    xrStringToPath(state.instance, "/compositor/cpu_frametime", &state.perfPathCompositorCpuFrametime);
    xrStringToPath(state.instance, "/compositor/gpu_frametime", &state.perfPathCompositorGpuFrametime);
    xrStringToPath(state.instance, "/compositor/dropped_frame_count", &state.perfPathCompositorDroppedFrameCount);
    xrStringToPath(state.instance, "/compositor/spacewarp_mode", &state.perfPathCompositorSpacewarpMode);
    xrStringToPath(state.instance, "/device/cpu_utilization_average", &state.perfPathDeviceCpuUtilAverage);
    xrStringToPath(state.instance, "/device/cpu_utilization_worst", &state.perfPathDeviceCpuUtilWorst);
    xrStringToPath(state.instance, "/device/gpu_utilization", &state.perfPathDeviceGpuUtil);

    XrPerformanceMetricsStateMETA enableState{XR_TYPE_PERFORMANCE_METRICS_STATE_META};
    enableState.enabled = XR_TRUE;
    XrResult r = state.pfnSetPerformanceMetricsStateMETA(state.session, &enableState);
    if (XR_FAILED(r)) {
        LOGE("PerfMetrics: xrSetPerformanceMetricsStateMETA falhou (%d) — contadores ficarao invalidos", r);
        state.perfMetricsStateEnabled = false;
        return;
    }
    state.perfMetricsStateEnabled = true;
    LOGI("PerfMetrics: sistema de metricas habilitado via xrSetPerformanceMetricsStateMETA");
}

// Consulta um contador e devolve true (setando out_value) se o runtime devolveu um valor
// valido nesta amostra — ver XR_PERFORMANCE_METRICS_COUNTER_*_VALUE_VALID_BIT_META. "Nao
// suportado"/sem dado precisa ficar distinto de zero (D-04); o chamador usa o retorno pra
// setar/limpar o bit correspondente em AppState::perfMetricsValidMask.
static bool QueryPerfCounterFloat(AppState& state, XrPath path, float& out_value) {
    if (path == XR_NULL_PATH) return false;
    XrPerformanceMetricsCounterMETA counter{XR_TYPE_PERFORMANCE_METRICS_COUNTER_META};
    if (XR_FAILED(state.pfnQueryPerformanceMetricsCounterMETA(state.session, path, &counter))) return false;
    if (!(counter.counterFlags & XR_PERFORMANCE_METRICS_COUNTER_FLOAT_VALUE_VALID_BIT_META)) return false;
    out_value = counter.floatValue;
    return true;
}

static bool QueryPerfCounterUint(AppState& state, XrPath path, uint32_t& out_value) {
    if (path == XR_NULL_PATH) return false;
    XrPerformanceMetricsCounterMETA counter{XR_TYPE_PERFORMANCE_METRICS_COUNTER_META};
    if (XR_FAILED(state.pfnQueryPerformanceMetricsCounterMETA(state.session, path, &counter))) return false;
    if (!(counter.counterFlags & XR_PERFORMANCE_METRICS_COUNTER_UINT_VALUE_VALID_BIT_META)) return false;
    out_value = counter.uintValue;
    return true;
}

// Amostrado a ~1Hz (ver chamada dentro do bloco decodedFpsPollAccumMs em RenderFrame) — a
// especificacao define o intervalo de medicao como responsabilidade do runtime, entao
// consultar a cada frame nao traria dado mais fresco, so mais chamadas. IMPORTANTE (8.1 do
// relatorio): estes 11 contadores sao SOMENTE DIAGNOSTICO — a especificacao proibe usa-los
// para governar comportamento do app. NUNCA alimentar QualityController com estes valores.
void PollPerformanceMetrics(AppState& state) {
    if (!state.supportsPerfMetrics || !state.perfMetricsStateEnabled) return;

    uint32_t mask = 0;
    if (QueryPerfCounterFloat(state, state.perfPathAppCpuFrametime, state.perfAppCpuFrametimeMs)) mask |= (1u << 0);
    if (QueryPerfCounterFloat(state, state.perfPathAppGpuFrametime, state.perfAppGpuFrametimeMs)) mask |= (1u << 1);
    if (QueryPerfCounterFloat(state, state.perfPathMotionToPhotonLatency, state.perfMotionToPhotonLatencyMs)) mask |= (1u << 2);
    if (QueryPerfCounterFloat(state, state.perfPathCompositorCpuFrametime, state.perfCompositorCpuFrametimeMs)) mask |= (1u << 3);
    if (QueryPerfCounterFloat(state, state.perfPathCompositorGpuFrametime, state.perfCompositorGpuFrametimeMs)) mask |= (1u << 4);
    if (QueryPerfCounterUint(state, state.perfPathCompositorDroppedFrameCount, state.perfCompositorDroppedFrameCount)) mask |= (1u << 5);
    if (QueryPerfCounterUint(state, state.perfPathCompositorSpacewarpMode, state.perfCompositorSpacewarpMode)) mask |= (1u << 6);
    if (QueryPerfCounterFloat(state, state.perfPathDeviceCpuUtilAverage, state.perfDeviceCpuUtilAverage)) mask |= (1u << 7);
    if (QueryPerfCounterFloat(state, state.perfPathDeviceCpuUtilWorst, state.perfDeviceCpuUtilWorst)) mask |= (1u << 8);
    if (QueryPerfCounterFloat(state, state.perfPathDeviceGpuUtil, state.perfDeviceGpuUtil)) mask |= (1u << 9);
    state.perfMetricsValidMask = mask;
}

// F8: declara à ADPF a duração de frame
// alvo e a thread que faz o trabalho critico — mesma thread ja registrada via
// xrSetAndroidApplicationThreadKHR logo antes desta chamada (ver comentario la: "unica thread
// nativa do app"). API 33+; checa a versao do SISTEMA em runtime (nao so a de compilacao),
// porque o app roda em minSdk 26 mesmo com o manifest limitando supportedDevices a quest3/
// quest3s (que reportam API 34 mas o build nao pode assumir isso).
void SetupAdpfSession(AppState& state) {
    if (android_get_device_api_level() < 33) {
        LOGI("ADPF: API do dispositivo < 33 — sessao nao criada");
        return;
    }
    void* lib = dlopen("libandroid.so", RTLD_NOW);
    if (lib == nullptr) {
        LOGW("ADPF: dlopen(libandroid.so) falhou");
        return;
    }
    state.adpfGetManager = reinterpret_cast<AppState::PFN_APerformanceHint_getManager>(
        dlsym(lib, "APerformanceHint_getManager"));
    state.adpfCreateSession = reinterpret_cast<AppState::PFN_APerformanceHint_createSession>(
        dlsym(lib, "APerformanceHint_createSession"));
    state.adpfUpdateTargetWorkDuration = reinterpret_cast<AppState::PFN_APerformanceHint_updateTargetWorkDuration>(
        dlsym(lib, "APerformanceHint_updateTargetWorkDuration"));
    state.adpfReportActualWorkDuration = reinterpret_cast<AppState::PFN_APerformanceHint_reportActualWorkDuration>(
        dlsym(lib, "APerformanceHint_reportActualWorkDuration"));

    if (state.adpfGetManager == nullptr || state.adpfCreateSession == nullptr ||
        state.adpfUpdateTargetWorkDuration == nullptr || state.adpfReportActualWorkDuration == nullptr) {
        LOGW("ADPF: dlsym falhou para um ou mais simbolos — indisponivel neste runtime");
        return;
    }

    APerformanceHintManager* manager = state.adpfGetManager();
    if (manager == nullptr) {
        LOGW("ADPF: APerformanceHint_getManager() devolveu nulo — indisponivel neste runtime");
        return;
    }
    float refreshRate = (state.displayRefreshRate > 0.0f) ? state.displayRefreshRate : 90.0f;
    int64_t targetNs = static_cast<int64_t>((1000.0f / refreshRate) * 1e6f);
    pid_t tid = gettid();
    APerformanceHintSession* session = state.adpfCreateSession(manager, &tid, 1, targetNs);
    if (session == nullptr) {
        LOGW("ADPF: APerformanceHint_createSession falhou");
        return;
    }
    state.adpfManager = manager;
    state.adpfSession = session;
    state.adpfLastTargetRefreshRate = refreshRate;
    state.supportsAdpf = true;
    LOGI("ADPF: sessao criada (tid=%d, target=%.2fHz/%lldns)", (int)tid, refreshRate, (long long)targetNs);
}

// Chamado uma vez por frame, junto da medicao de frameMs (RenderFrame) — reporta ao SO quanto
// tempo o frame realmente levou, pra ele ajustar escalonamento/frequencia de CPU/GPU pro
// proximo. Atualiza o alvo declarado so quando a taxa de atualizacao muda (troca de 72/90/
//120Hz), nao a cada frame.
void ReportAdpfWorkDuration(AppState& state, float frameMs) {
    if (!state.supportsAdpf || state.adpfSession == nullptr) return;

    if (state.displayRefreshRate > 0.0f && state.displayRefreshRate != state.adpfLastTargetRefreshRate) {
        int64_t targetNs = static_cast<int64_t>((1000.0f / state.displayRefreshRate) * 1e6f);
        state.adpfUpdateTargetWorkDuration(state.adpfSession, targetNs);
        state.adpfLastTargetRefreshRate = state.displayRefreshRate;
    }

    int64_t actualNs = static_cast<int64_t>(frameMs * 1e6f);
    if (actualNs > 0) {
        state.adpfReportActualWorkDuration(state.adpfSession, actualNs);
    }
}

// Sincroniza o estado efetivo com get_passthrough_enabled() e formato de tela.
// Nao usa OXR() (que aborta): start/resume/pause podem falhar transitoriamente
// numa transicao de foco (sessao nao rodando) — logamos e tentamos de novo no
// proximo poll.
void UpdatePassthrough(AppState& state) {
    if (!state.supportsPassthrough || state.passthroughLayer == XR_NULL_HANDLE) return;

    const bool userDesired = get_passthrough_enabled() != 0;
    const bool chromaKeyActive = get_chroma_key_enabled() != 0;
    // Otimização de GPU (Phase 0.3 Seção 2): em modos 360° esféricos a geometria opaca
    // cobre 100% do campo de visão, pausamos a camada para economizar 15-20% de GPU,
    // a menos que o Chroma Key esteja ativo (onde o fundo 360 é recortado para o passthrough).
    const bool desired = userDesired && (!Is360Mode(state.screenMode) || chromaKeyActive);

    if (desired != state.passthroughActive) {
        if (desired) {
            XrResult rs = state.pfnPassthroughStartFB(state.passthrough);
            XrResult rl = state.pfnPassthroughLayerResumeFB(state.passthroughLayer);
            if (XR_FAILED(rs) || XR_FAILED(rl)) {
                LOGW("Passthrough: falha ao ativar (start=%d resume=%d) — nova tentativa no proximo poll", rs, rl);
                return;
            }
            state.passthroughActive = true;
            state.appliedPassthroughOpacity = -1.0f; // Força reaplicação de estilo
            state.appliedPassthroughEdge = 0xFFFFFFFF;
            LOGI("Passthrough: ATIVADO (mundo real visivel atras do video)");
        } else {
            XrResult rl = state.pfnPassthroughLayerPauseFB(state.passthroughLayer);
            XrResult rs = state.pfnPassthroughPauseFB(state.passthrough);
            if (XR_FAILED(rl) || XR_FAILED(rs)) {
                LOGW("Passthrough: falha ao desativar (pauseLayer=%d pause=%d) — nova tentativa no proximo poll", rl, rs);
                return;
            }
            state.passthroughActive = false;
            LOGI("Passthrough: DESATIVADO (ambiente virtual)");
        }
    }

    // T2.4: Aplicação de estilo/opacidade e edge rendering
    if (state.passthroughActive && state.pfnPassthroughLayerSetStyleFB != nullptr) {
        float opacity = get_passthrough_opacity();
        uint32_t edge = get_passthrough_edge_rendering();
        if (fabsf(opacity - state.appliedPassthroughOpacity) > 0.005f || edge != state.appliedPassthroughEdge) {
            XrPassthroughStyleFB style{XR_TYPE_PASSTHROUGH_STYLE_FB};
            style.next = nullptr;
            style.textureOpacityFactor = std::max(0.0f, std::min(1.0f, opacity));
            if (edge != 0) {
                style.edgeColor = {0.0f, 0.8f, 1.0f, 1.0f}; // Ciano sutil de alto contraste
            } else {
                style.edgeColor = {0.0f, 0.0f, 0.0f, 0.0f};
            }
            XrResult r = state.pfnPassthroughLayerSetStyleFB(state.passthroughLayer, &style);
            if (XR_SUCCEEDED(r)) {
                state.appliedPassthroughOpacity = opacity;
                state.appliedPassthroughEdge = edge;
                LOGI("Passthrough: estilo atualizado (opacidade=%.2f, edge=%u)", opacity, edge);
            }
        }
    }
}

void DestroyPassthrough(AppState& state) {
    if (state.passthroughLayer != XR_NULL_HANDLE && state.pfnDestroyPassthroughLayerFB != nullptr) {
        if (state.passthroughActive && state.pfnPassthroughLayerPauseFB != nullptr) {
            state.pfnPassthroughLayerPauseFB(state.passthroughLayer);
        }
        state.pfnDestroyPassthroughLayerFB(state.passthroughLayer);
        state.passthroughLayer = XR_NULL_HANDLE;
    }
    if (state.passthrough != XR_NULL_HANDLE && state.pfnDestroyPassthroughFB != nullptr) {
        if (state.passthroughActive && state.pfnPassthroughPauseFB != nullptr) {
            state.pfnPassthroughPauseFB(state.passthrough);
        }
        state.pfnDestroyPassthroughFB(state.passthrough);
        state.passthrough = XR_NULL_HANDLE;
    }
    state.passthroughActive = false;
}

// Fase 0.3 Seção 5: Setup e Cleanup de Hand Tracking (XR_EXT_hand_tracking)
void SetupHandTracking(AppState& state) {
    if (!state.supportsHandTracking || state.pfnCreateHandTrackerEXT == nullptr) return;

    XrHandTrackerCreateInfoEXT createInfo{XR_TYPE_HAND_TRACKER_CREATE_INFO_EXT};
    createInfo.handJointSet = XR_HAND_JOINT_SET_DEFAULT_EXT;

    createInfo.hand = XR_HAND_LEFT_EXT;
    XrResult resL = state.pfnCreateHandTrackerEXT(state.session, &createInfo, &state.leftHandTracker);
    if (resL == XR_SUCCESS) {
        LOGI("OpenXR: Hand tracker esquerdo criado com sucesso");
    } else {
        LOGE("OpenXR: Falha ao criar hand tracker esquerdo (res=%d)", (int)resL);
        state.leftHandTracker = XR_NULL_HANDLE;
    }

    createInfo.hand = XR_HAND_RIGHT_EXT;
    XrResult resR = state.pfnCreateHandTrackerEXT(state.session, &createInfo, &state.rightHandTracker);
    if (resR == XR_SUCCESS) {
        LOGI("OpenXR: Hand tracker direito criado com sucesso");
    } else {
        LOGE("OpenXR: Falha ao criar hand tracker direito (res=%d)", (int)resR);
        state.rightHandTracker = XR_NULL_HANDLE;
    }
}

void DestroyHandTracking(AppState& state) {
    if (state.pfnDestroyHandTrackerEXT != nullptr) {
        if (state.leftHandTracker != XR_NULL_HANDLE) {
            state.pfnDestroyHandTrackerEXT(state.leftHandTracker);
            state.leftHandTracker = XR_NULL_HANDLE;
        }
        if (state.rightHandTracker != XR_NULL_HANDLE) {
            state.pfnDestroyHandTrackerEXT(state.rightHandTracker);
            state.rightHandTracker = XR_NULL_HANDLE;
        }
    }
    state.leftHandFilter.Reset();
    state.rightHandFilter.Reset();
    state.handTrackingActive = false;
    LOGI("OpenXR: Hand trackers destruidos com sucesso");
}

void ApplyFoveation(AppState& state, uint32_t level, float verticalOffset) {
    if (state.pfnCreateFoveationProfileFB == nullptr) {
        state.pfnCreateFoveationProfileFB =
            LoadXrFunction<PFN_xrCreateFoveationProfileFB>(state.instance, "xrCreateFoveationProfileFB");
        state.pfnDestroyFoveationProfileFB =
            LoadXrFunction<PFN_xrDestroyFoveationProfileFB>(state.instance, "xrDestroyFoveationProfileFB");
        state.pfnUpdateSwapchainFB =
            LoadXrFunction<PFN_xrUpdateSwapchainFB>(state.instance, "xrUpdateSwapchainFB");
    }

    if (state.pfnCreateFoveationProfileFB == nullptr ||
        state.pfnDestroyFoveationProfileFB == nullptr ||
        state.pfnUpdateSwapchainFB == nullptr) {
        LOGW("Foveated Rendering: funcoes de extensao nao disponiveis no runtime");
        return;
    }

    XrFoveationLevelFB xrLevel = XR_FOVEATION_LEVEL_NONE_FB;
    switch (level) {
        case 1: xrLevel = XR_FOVEATION_LEVEL_LOW_FB; break;
        case 2: xrLevel = XR_FOVEATION_LEVEL_MEDIUM_FB; break;
        case 3: xrLevel = XR_FOVEATION_LEVEL_HIGH_FB; break;
        case 0:
        default:
            xrLevel = XR_FOVEATION_LEVEL_NONE_FB;
            break;
    }

    XrFoveationLevelProfileCreateInfoFB levelInfo{XR_TYPE_FOVEATION_LEVEL_PROFILE_CREATE_INFO_FB};
    levelInfo.level = xrLevel;
    levelInfo.verticalOffset = verticalOffset;
    levelInfo.dynamic = XR_FOVEATION_DYNAMIC_DISABLED_FB; // Níveis discretos gerenciados por QualityController (G2/G3)

    XrFoveationProfileCreateInfoFB profileInfo{XR_TYPE_FOVEATION_PROFILE_CREATE_INFO_FB};
    profileInfo.next = &levelInfo;

    XrFoveationProfileFB newProfile = XR_NULL_HANDLE;
    XrResult createRes = state.pfnCreateFoveationProfileFB(state.session, &profileInfo, &newProfile);
    if (XR_FAILED(createRes)) {
        LOGW("Foveated Rendering: falha em xrCreateFoveationProfileFB (res=%d)", createRes);
        return;
    }

    XrSwapchainStateFoveationFB swapchainState{XR_TYPE_SWAPCHAIN_STATE_FOVEATION_FB};
    swapchainState.flags = 0;
    swapchainState.profile = newProfile;
    bool updateFailed = false;
    for (auto& eyeChain : state.eyes) {
        XrResult updateRes = state.pfnUpdateSwapchainFB(
            eyeChain.handle, reinterpret_cast<XrSwapchainStateBaseHeaderFB*>(&swapchainState));
        if (XR_FAILED(updateRes)) {
            LOGW("Foveated Rendering: falha em xrUpdateSwapchainFB (res=%d)", updateRes);
            updateFailed = true;
        }
    }

    if (!updateFailed) {
        // So destroi o profile ANTERIOR depois dos swapchains ja apontarem pro novo
        if (state.foveationProfile != XR_NULL_HANDLE) {
            state.pfnDestroyFoveationProfileFB(state.foveationProfile);
        }
        state.foveationProfile = newProfile;
        state.foveationCurrentlyApplied = (level != 0);
        state.foveationCurrentlyAppliedLevel = level;
        state.foveationCurrentlyAppliedOffset = verticalOffset;
        LOGI("Foveated Rendering: aplicado nivel=%u offset=%.1f (discreto)", level, verticalOffset);
    } else {
        state.pfnDestroyFoveationProfileFB(newProfile);
    }
}

static bool HasStencilComponent(VkFormat format) {
    return format == VK_FORMAT_D32_SFLOAT_S8_UINT ||
           format == VK_FORMAT_D24_UNORM_S8_UINT ||
           format == VK_FORMAT_D16_UNORM_S8_UINT;
}

static VkFormat FindSupportedDepthFormat(AppState& state) {
    const VkFormat candidates[] = {
        VK_FORMAT_D32_SFLOAT,
        VK_FORMAT_D32_SFLOAT_S8_UINT,
        VK_FORMAT_D24_UNORM_S8_UINT,
        VK_FORMAT_D16_UNORM,
        VK_FORMAT_D16_UNORM_S8_UINT
    };
    for (VkFormat format : candidates) {
        VkFormatProperties props{};
        vkGetPhysicalDeviceFormatProperties(state.vkPhysicalDevice, format, &props);
        if ((props.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) ==
            VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
            LOGI("Vulkan: Formato de profundidade selecionado: %d", static_cast<int>(format));
            return format;
        }
    }
    LOGE("Vulkan: Nenhum formato de depth buffer suportado pelo dispositivo!");
    std::abort();
}

uint32_t FindMemoryType(AppState& state, uint32_t typeBits, VkMemoryPropertyFlags properties) {
    VkPhysicalDeviceMemoryProperties memProps{};
    vkGetPhysicalDeviceMemoryProperties(state.vkPhysicalDevice, &memProps);
    for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
        const bool typeSupported = (typeBits & (1u << i)) != 0;
        const bool hasProperties =
            (memProps.memoryTypes[i].propertyFlags & properties) == properties;
        if (typeSupported && hasProperties) return i;
    }
    LOGE("Nenhum tipo de memoria Vulkan compativel encontrado (typeBits=0x%x)", typeBits);
    std::abort();
}

static uint32_t FindMemoryTypeWithFallback(AppState& state, uint32_t typeBits,
                                           VkMemoryPropertyFlags preferred,
                                           VkMemoryPropertyFlags fallback) {
    VkPhysicalDeviceMemoryProperties memProps{};
    vkGetPhysicalDeviceMemoryProperties(state.vkPhysicalDevice, &memProps);
    for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
        if ((typeBits & (1u << i)) && ((memProps.memoryTypes[i].propertyFlags & preferred) == preferred)) {
            return i;
        }
    }
    for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
        if ((typeBits & (1u << i)) && ((memProps.memoryTypes[i].propertyFlags & fallback) == fallback)) {
            return i;
        }
    }
    LOGE("FindMemoryTypeWithFallback: nenhum tipo compativel (preferred=0x%x, fallback=0x%x)", preferred, fallback);
    std::abort();
}

// RenderPass with 4x MSAA transient color + depth attachments resolved on-chip
// into the 1x OpenXR swapchain image via pResolveAttachments (falls back to 1x
// if the device does not advertise 4x color+depth or debug.tucavr.msaa=1).
// Transient MSAA color and depth use loadOp=CLEAR and storeOp=DONT_CARE with
// lazy allocation so they stay in Adreno 740 on-chip GMEM without DRAM writeback.
void CreateRenderPass(AppState& state) {
    state.depthFormat = FindSupportedDepthFormat(state);

    VkPhysicalDeviceProperties devProps{};
    vkGetPhysicalDeviceProperties(state.vkPhysicalDevice, &devProps);

    char msaaProp[PROP_VALUE_MAX] = {};
    __system_property_get("debug.tucavr.msaa", msaaProp);
    const uint32_t requestedSamples = vrplayer::ParseMsaaOverrideProperty(msaaProp);
    const uint32_t selectedSamples = vrplayer::SelectEyeMsaaSampleCount(
        devProps.limits.framebufferColorSampleCounts,
        devProps.limits.framebufferDepthSampleCounts,
        requestedSamples);
    state.msaaSamples = static_cast<VkSampleCountFlagBits>(selectedSamples);
    const vrplayer::EyeRenderPassMsaaConfig msaaCfg =
        vrplayer::BuildEyeRenderPassMsaaConfig(
            state.msaaSamples, state.swapchainFormat, state.depthFormat, state.useFoveationFdm);

    VkAttachmentReference colorRef{};
    colorRef.attachment = msaaCfg.colorAttachmentIndex;
    colorRef.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkAttachmentReference depthRef{};
    depthRef.attachment = msaaCfg.depthAttachmentIndex;
    depthRef.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

    VkAttachmentReference resolveRef{};
    resolveRef.attachment = msaaCfg.resolveAttachmentIndex;
    resolveRef.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colorRef;
    subpass.pResolveAttachments = msaaCfg.hasResolveAttachment ? &resolveRef : nullptr;
    subpass.pDepthStencilAttachment = &depthRef;

    VkSubpassDependency dependency{};
    dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
    dependency.dstSubpass = 0;
    dependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                              VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
    dependency.srcAccessMask = 0;
    dependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                              VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
    dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                               VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

    VkRenderPassFragmentDensityMapCreateInfoEXT fdmCreateInfo{
        VK_STRUCTURE_TYPE_RENDER_PASS_FRAGMENT_DENSITY_MAP_CREATE_INFO_EXT};
    if (state.useFoveationFdm) {
        fdmCreateInfo.fragmentDensityMapAttachment.attachment = msaaCfg.fdmAttachmentIndex;
        fdmCreateInfo.fragmentDensityMapAttachment.layout =
            VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT;
    }

    VkRenderPassCreateInfo renderPassInfo{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    renderPassInfo.pNext = state.useFoveationFdm ? &fdmCreateInfo : nullptr;
    renderPassInfo.attachmentCount = msaaCfg.attachmentCount;
    renderPassInfo.pAttachments = msaaCfg.attachments.data();
    renderPassInfo.subpassCount = 1;
    renderPassInfo.pSubpasses = &subpass;
    renderPassInfo.dependencyCount = 1;
    renderPassInfo.pDependencies = &dependency;
    VKR(vkCreateRenderPass(state.vkDevice, &renderPassInfo, nullptr, &state.renderPass));
    LOGI("CreateRenderPass: renderPass created with color (%d), depth (%d), msaa=%ux (prop='%s'), fdm=%s",
         state.swapchainFormat, state.depthFormat, selectedSamples, msaaProp,
         state.useFoveationFdm ? "true" : "false");
}

// Per swapchain image: 1x resolve VkImageView + optional transient 4x MSAA color
// VkImage/VkImageView + transient depth VkImage/VkImageView + VkFramebuffer.
void CreateFramebuffers(AppState& state) {
    const vrplayer::EyeRenderPassMsaaConfig msaaCfg =
        vrplayer::BuildEyeRenderPassMsaaConfig(
            state.msaaSamples, state.swapchainFormat, state.depthFormat, state.useFoveationFdm);

    for (auto& eyeChain : state.eyes) {
        eyeChain.imageViews.resize(eyeChain.images.size());
        eyeChain.framebuffers.resize(eyeChain.images.size());
        if (msaaCfg.hasResolveAttachment) {
            eyeChain.msaaColorImages.resize(eyeChain.images.size(), VK_NULL_HANDLE);
            eyeChain.msaaColorMemories.resize(eyeChain.images.size(), VK_NULL_HANDLE);
            eyeChain.msaaColorImageViews.resize(eyeChain.images.size(), VK_NULL_HANDLE);
        }
        eyeChain.depthImages.resize(eyeChain.images.size());
        eyeChain.depthMemories.resize(eyeChain.images.size());
        eyeChain.depthImageViews.resize(eyeChain.images.size());

        for (size_t i = 0; i < eyeChain.images.size(); i++) {
            VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            viewInfo.image = eyeChain.images[i].image;
            viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
            viewInfo.format = state.swapchainFormat;
            viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            viewInfo.subresourceRange.levelCount = 1;
            viewInfo.subresourceRange.layerCount = 1;
            VKR(vkCreateImageView(state.vkDevice, &viewInfo, nullptr, &eyeChain.imageViews[i]));

            if (msaaCfg.hasResolveAttachment) {
                VkImageCreateInfo msaaImageInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
                msaaImageInfo.imageType = VK_IMAGE_TYPE_2D;
                msaaImageInfo.extent.width = static_cast<uint32_t>(eyeChain.width);
                msaaImageInfo.extent.height = static_cast<uint32_t>(eyeChain.height);
                msaaImageInfo.extent.depth = 1;
                msaaImageInfo.mipLevels = 1;
                msaaImageInfo.arrayLayers = 1;
                msaaImageInfo.format = state.swapchainFormat;
                msaaImageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
                msaaImageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                msaaImageInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                      VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
                msaaImageInfo.samples = state.msaaSamples;
                msaaImageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

                VkResult msaaRes = vkCreateImage(
                    state.vkDevice, &msaaImageInfo, nullptr, &eyeChain.msaaColorImages[i]);
                const bool msaaIsTransient = (msaaRes == VK_SUCCESS);
                if (!msaaIsTransient) {
                    msaaImageInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
                    VKR(vkCreateImage(
                        state.vkDevice, &msaaImageInfo, nullptr, &eyeChain.msaaColorImages[i]));
                }

                VkMemoryRequirements msaaMemReq{};
                vkGetImageMemoryRequirements(
                    state.vkDevice, eyeChain.msaaColorImages[i], &msaaMemReq);

                VkMemoryAllocateInfo msaaAllocInfo{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
                msaaAllocInfo.allocationSize = msaaMemReq.size;
                msaaAllocInfo.memoryTypeIndex = FindMemoryTypeWithFallback(
                    state, msaaMemReq.memoryTypeBits,
                    msaaIsTransient ? VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT
                                    : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
                VKR(vkAllocateMemory(
                    state.vkDevice, &msaaAllocInfo, nullptr, &eyeChain.msaaColorMemories[i]));
                VKR(vkBindImageMemory(
                    state.vkDevice, eyeChain.msaaColorImages[i], eyeChain.msaaColorMemories[i], 0));

                VkImageViewCreateInfo msaaViewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
                msaaViewInfo.image = eyeChain.msaaColorImages[i];
                msaaViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
                msaaViewInfo.format = state.swapchainFormat;
                msaaViewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                msaaViewInfo.subresourceRange.baseMipLevel = 0;
                msaaViewInfo.subresourceRange.levelCount = 1;
                msaaViewInfo.subresourceRange.baseArrayLayer = 0;
                msaaViewInfo.subresourceRange.layerCount = 1;
                VKR(vkCreateImageView(
                    state.vkDevice, &msaaViewInfo, nullptr, &eyeChain.msaaColorImageViews[i]));
            }

            // Create Depth Image for this framebuffer
            VkImageCreateInfo depthImageInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            depthImageInfo.imageType = VK_IMAGE_TYPE_2D;
            depthImageInfo.extent.width = static_cast<uint32_t>(eyeChain.width);
            depthImageInfo.extent.height = static_cast<uint32_t>(eyeChain.height);
            depthImageInfo.extent.depth = 1;
            depthImageInfo.mipLevels = 1;
            depthImageInfo.arrayLayers = 1;
            depthImageInfo.format = state.depthFormat;
            depthImageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
            depthImageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            depthImageInfo.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                                   VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
            depthImageInfo.samples = state.msaaSamples;
            depthImageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

            // Fallback without TRANSIENT_ATTACHMENT_BIT if rejected by the driver
            VkResult imgRes = vkCreateImage(state.vkDevice, &depthImageInfo, nullptr, &eyeChain.depthImages[i]);
            const bool depthIsTransient = (imgRes == VK_SUCCESS);
            if (!depthIsTransient) {
                depthImageInfo.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
                VKR(vkCreateImage(state.vkDevice, &depthImageInfo, nullptr, &eyeChain.depthImages[i]));
            }

            VkMemoryRequirements memReq{};
            vkGetImageMemoryRequirements(state.vkDevice, eyeChain.depthImages[i], &memReq);

            VkMemoryAllocateInfo allocInfo{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            allocInfo.allocationSize = memReq.size;
            allocInfo.memoryTypeIndex = FindMemoryTypeWithFallback(
                state, memReq.memoryTypeBits,
                depthIsTransient ? VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT
                                 : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            VKR(vkAllocateMemory(state.vkDevice, &allocInfo, nullptr, &eyeChain.depthMemories[i]));
            VKR(vkBindImageMemory(state.vkDevice, eyeChain.depthImages[i], eyeChain.depthMemories[i], 0));

            VkImageViewCreateInfo depthViewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            depthViewInfo.image = eyeChain.depthImages[i];
            depthViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
            depthViewInfo.format = state.depthFormat;
            depthViewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
            if (HasStencilComponent(state.depthFormat)) {
                depthViewInfo.subresourceRange.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
            }
            depthViewInfo.subresourceRange.baseMipLevel = 0;
            depthViewInfo.subresourceRange.levelCount = 1;
            depthViewInfo.subresourceRange.baseArrayLayer = 0;
            depthViewInfo.subresourceRange.layerCount = 1;
            VKR(vkCreateImageView(state.vkDevice, &depthViewInfo, nullptr, &eyeChain.depthImageViews[i]));

            std::array<VkImageView, 4> attachments{};
            if (msaaCfg.hasResolveAttachment) {
                attachments[0] = eyeChain.msaaColorImageViews[i];
                attachments[1] = eyeChain.depthImageViews[i];
                attachments[2] = eyeChain.imageViews[i];
                if (state.useFoveationFdm) {
                    attachments[3] = eyeChain.fdmImageViews[i];
                }
            } else {
                attachments[0] = eyeChain.imageViews[i];
                attachments[1] = eyeChain.depthImageViews[i];
                if (state.useFoveationFdm) {
                    attachments[2] = eyeChain.fdmImageViews[i];
                }
            }

            VkFramebufferCreateInfo fbInfo{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
            fbInfo.renderPass = state.renderPass;
            fbInfo.attachmentCount = msaaCfg.attachmentCount;
            fbInfo.pAttachments = attachments.data();
            fbInfo.width = static_cast<uint32_t>(eyeChain.width);
            fbInfo.height = static_cast<uint32_t>(eyeChain.height);
            fbInfo.layers = 1;
            VKR(vkCreateFramebuffer(state.vkDevice, &fbInfo, nullptr, &eyeChain.framebuffers[i]));
        }
    }
}

// Quad unitario em espaco local (-0.5..0.5 em X/Y, Z=0), escalado/posicionado
// via a matriz MVP no push constant — ver RenderFrame. Memoria host-visible
// simples (sem staging buffer): 4 vertices e um buffer estatico, nao vale a
// complexidade de um upload via memoria device-local ainda.
void CreateQuadVertexBuffer(AppState& state) {
    const float vertices[] = {
        -0.5f, -0.5f, 0.0f,
        0.5f,  -0.5f, 0.0f,
        -0.5f, 0.5f,  0.0f,
        0.5f,  0.5f,  0.0f,
    };

    VkBufferCreateInfo bufferInfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bufferInfo.size = sizeof(vertices);
    bufferInfo.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VKR(vkCreateBuffer(state.vkDevice, &bufferInfo, nullptr, &state.quadVertexBuffer));

    VkMemoryRequirements memReq{};
    vkGetBufferMemoryRequirements(state.vkDevice, state.quadVertexBuffer, &memReq);

    VkMemoryAllocateInfo allocInfo{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocInfo.allocationSize = memReq.size;
    allocInfo.memoryTypeIndex = FindMemoryType(
        state, memReq.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VKR(vkAllocateMemory(state.vkDevice, &allocInfo, nullptr, &state.quadVertexMemory));
    VKR(vkBindBufferMemory(state.vkDevice, state.quadVertexBuffer, state.quadVertexMemory, 0));

    void* mapped = nullptr;
    VKR(vkMapMemory(state.vkDevice, state.quadVertexMemory, 0, sizeof(vertices), 0, &mapped));
    std::memcpy(mapped, vertices, sizeof(vertices));
    vkUnmapMemory(state.vkDevice, state.quadVertexMemory);
}

// Estagio 3: vertex buffer do quad de video com posicao (XYZ) e UV (ST).
// Os UVs sao 0..1 com origem no canto superior esquerdo — mesma convencao
// do caminho GLES (GL_TEXTURE_EXTERNAL_OES usa coordenadas normais).
void CreateVideoVertexBuffer(AppState& state) {
    // Interleaved: XYZ + UV, 5 floats por vertice, triangle strip.
    const float vertices[] = {
        -0.5f, -0.5f, 0.0f,  0.0f, 1.0f,  // bottom-left
         0.5f, -0.5f, 0.0f,  1.0f, 1.0f,  // bottom-right
        -0.5f,  0.5f, 0.0f,  0.0f, 0.0f,  // top-left
         0.5f,  0.5f, 0.0f,  1.0f, 0.0f,  // top-right
    };

    VkBufferCreateInfo bufferInfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bufferInfo.size = sizeof(vertices);
    bufferInfo.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VKR(vkCreateBuffer(state.vkDevice, &bufferInfo, nullptr, &state.videoVertexBuffer));

    VkMemoryRequirements memReq{};
    vkGetBufferMemoryRequirements(state.vkDevice, state.videoVertexBuffer, &memReq);

    VkMemoryAllocateInfo allocInfo{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocInfo.allocationSize = memReq.size;
    allocInfo.memoryTypeIndex = FindMemoryType(
        state, memReq.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VKR(vkAllocateMemory(state.vkDevice, &allocInfo, nullptr, &state.videoVertexMemory));
    VKR(vkBindBufferMemory(state.vkDevice, state.videoVertexBuffer, state.videoVertexMemory, 0));

    void* mapped = nullptr;
    VKR(vkMapMemory(state.vkDevice, state.videoVertexMemory, 0, sizeof(vertices), 0, &mapped));
    std::memcpy(mapped, vertices, sizeof(vertices));
    vkUnmapMemory(state.vkDevice, state.videoVertexMemory);
}

void CreateCurvedVideoVertexBuffer(AppState& state) {
    const uint32_t maxVertices = (vrplayer::kCurvedScreenSlices + 1) * 2;
    const VkDeviceSize bufferSize = maxVertices * sizeof(vrplayer::ScreenVertex);

    VkBufferCreateInfo bufferInfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bufferInfo.size = bufferSize;
    bufferInfo.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VKR(vkCreateBuffer(state.vkDevice, &bufferInfo, nullptr, &state.curvedVideoVertexBuffer));

    VkMemoryRequirements memReq{};
    vkGetBufferMemoryRequirements(state.vkDevice, state.curvedVideoVertexBuffer, &memReq);

    VkMemoryAllocateInfo allocInfo{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocInfo.allocationSize = memReq.size;
    allocInfo.memoryTypeIndex = FindMemoryType(
        state, memReq.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VKR(vkAllocateMemory(state.vkDevice, &allocInfo, nullptr, &state.curvedVideoVertexMemory));
    VKR(vkBindBufferMemory(state.vkDevice, state.curvedVideoVertexBuffer, state.curvedVideoVertexMemory, 0));

    state.lastGeneratedCurvature = -1.0f;
    state.lastGeneratedScaleX = -1.0f;
    state.lastGeneratedScaleY = -1.0f;
    state.curvedVideoVertexCount = 0;
}

void WaitForAllFences(AppState& state) {
    if (state.vkDevice != VK_NULL_HANDLE && state.inFlightFences[0] != VK_NULL_HANDLE) {
        vkWaitForFences(state.vkDevice, AppState::kMaxFramesInFlight, state.inFlightFences, VK_TRUE, 1000000000ULL);
    }
}

void UpdateCurvedScreenVertexBuffer(AppState& state) {
    if (state.curvedVideoVertexBuffer == VK_NULL_HANDLE || state.curvedVideoVertexMemory == VK_NULL_HANDLE) {
        return;
    }

    if (std::fabs(state.screenCurvature - state.lastGeneratedCurvature) < 1e-4f &&
        std::fabs(state.screenScaleX - state.lastGeneratedScaleX) < 1e-4f &&
        std::fabs(state.screenScaleY - state.lastGeneratedScaleY) < 1e-4f) {
        return;
    }

    const auto params = vrplayer::ComputeCurvedScreenParams(
        state.screenCurvature, state.screenScaleX, state.screenScaleY);
    std::vector<vrplayer::ScreenVertex> vertices;
    vrplayer::GenerateCurvedScreenVertices(params, vertices, vrplayer::kCurvedScreenSlices);

    WaitForAllFences(state);

    void* mapped = nullptr;
    const VkDeviceSize copySize = vertices.size() * sizeof(vrplayer::ScreenVertex);
    VKR(vkMapMemory(state.vkDevice, state.curvedVideoVertexMemory, 0, copySize, 0, &mapped));
    std::memcpy(mapped, vertices.data(), copySize);
    vkUnmapMemory(state.vkDevice, state.curvedVideoVertexMemory);

    state.lastGeneratedCurvature = state.screenCurvature;
    state.lastGeneratedScaleX = state.screenScaleX;
    state.lastGeneratedScaleY = state.screenScaleY;
    state.curvedVideoVertexCount = static_cast<uint32_t>(vertices.size());
}

VkShaderModule CreateShaderModule(AppState& state, const unsigned char* spirv, size_t size) {
    VkShaderModuleCreateInfo createInfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    createInfo.codeSize = size;
    createInfo.pCode = reinterpret_cast<const uint32_t*>(spirv);
    VkShaderModule module = VK_NULL_HANDLE;
    VKR(vkCreateShaderModule(state.vkDevice, &createInfo, nullptr, &module));
    return module;
}

// Pipeline minimo: sem descriptor sets (nao ha textura ate o Estagio 3), MVP
// + cor via push constant, viewport/scissor dinamicos (o tamanho e o mesmo
// todo frame, mas dynamic state e o padrao idiomatico e evita recriar o
// pipeline se isso mudar).
void CreateGraphicsPipeline(AppState& state) {
    VkShaderModule vertModule = CreateShaderModule(state, kQuadVertSpirv, kQuadVertSpirv_size);
    VkShaderModule fragModule = CreateShaderModule(state, kQuadFragSpirv, kQuadFragSpirv_size);

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertModule;
    stages[0].pName = "main";
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragModule;
    stages[1].pName = "main";

    VkVertexInputBindingDescription binding{};
    binding.binding = 0;
    binding.stride = sizeof(float) * 3;
    binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

    VkVertexInputAttributeDescription attribute{};
    attribute.location = 0;
    attribute.binding = 0;
    attribute.format = VK_FORMAT_R32G32B32_SFLOAT;
    attribute.offset = 0;

    VkPipelineVertexInputStateCreateInfo vertexInput{
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vertexInput.vertexBindingDescriptionCount = 1;
    vertexInput.pVertexBindingDescriptions = &binding;
    vertexInput.vertexAttributeDescriptionCount = 1;
    vertexInput.pVertexAttributeDescriptions = &attribute;

    VkPipelineInputAssemblyStateCreateInfo inputAssembly{
        VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;

    VkPipelineViewportStateCreateInfo viewportState{
        VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewportState.viewportCount = 1;
    viewportState.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo rasterizer{
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rasterizer.polygonMode = VK_POLYGON_MODE_FILL;
    rasterizer.cullMode = VK_CULL_MODE_NONE;
    rasterizer.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rasterizer.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo multisample{
        VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = state.msaaSamples;

    VkPipelineColorBlendAttachmentState blendAttachment{};
    blendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                      VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    blendAttachment.blendEnable = VK_FALSE;

    VkPipelineColorBlendStateCreateInfo colorBlend{
        VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    colorBlend.attachmentCount = 1;
    colorBlend.pAttachments = &blendAttachment;

    VkDynamicState dynamicStates[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamicState{
        VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamicState.dynamicStateCount = static_cast<uint32_t>(std::size(dynamicStates));
    dynamicState.pDynamicStates = dynamicStates;

    VkPushConstantRange pushConstantRange{};
    pushConstantRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    pushConstantRange.offset = 0;
    pushConstantRange.size = sizeof(QuadPushConstants);

    VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges = &pushConstantRange;
    VKR(vkCreatePipelineLayout(state.vkDevice, &layoutInfo, nullptr, &state.pipelineLayout));

    VkPipelineDepthStencilStateCreateInfo depthStencil{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    depthStencil.depthTestEnable = VK_TRUE;
    depthStencil.depthWriteEnable = VK_TRUE;
    depthStencil.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;

    VkGraphicsPipelineCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pipelineInfo.stageCount = 2;
    pipelineInfo.pStages = stages;
    pipelineInfo.pVertexInputState = &vertexInput;
    pipelineInfo.pInputAssemblyState = &inputAssembly;
    pipelineInfo.pViewportState = &viewportState;
    pipelineInfo.pRasterizationState = &rasterizer;
    pipelineInfo.pMultisampleState = &multisample;
    pipelineInfo.pColorBlendState = &colorBlend;
    pipelineInfo.pDepthStencilState = &depthStencil;
    pipelineInfo.pDynamicState = &dynamicState;
    pipelineInfo.layout = state.pipelineLayout;
    pipelineInfo.renderPass = state.renderPass;
    pipelineInfo.subpass = 0;
    VKR(vkCreateGraphicsPipelines(
        state.vkDevice, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &state.pipeline));

    vkDestroyShaderModule(state.vkDevice, vertModule, nullptr);
    vkDestroyShaderModule(state.vkDevice, fragModule, nullptr);
}

// ---------------------------------------------------------------------------
// 3D .cube Color LUT texture & sampler management
// ---------------------------------------------------------------------------

void UploadLut3DTexture(AppState& state, const uint8_t* rgba8, uint32_t size) {
    if (state.vkDevice == VK_NULL_HANDLE || state.vkQueue == VK_NULL_HANDLE) {
        return;
    }

    VKR(vkQueueWaitIdle(state.vkQueue));

    if (state.lutImageView != VK_NULL_HANDLE) {
        vkDestroyImageView(state.vkDevice, state.lutImageView, nullptr);
        state.lutImageView = VK_NULL_HANDLE;
    }
    if (state.lutImage != VK_NULL_HANDLE) {
        vkDestroyImage(state.vkDevice, state.lutImage, nullptr);
        state.lutImage = VK_NULL_HANDLE;
    }
    if (state.lutMemory != VK_NULL_HANDLE) {
        vkFreeMemory(state.vkDevice, state.lutMemory, nullptr);
        state.lutMemory = VK_NULL_HANDLE;
    }

    std::vector<uint8_t> defaultIdentity;
    if (rgba8 == nullptr || size < 2) {
        size = 2;
        defaultIdentity.resize(32);
        for (uint32_t b = 0; b < 2; ++b) {
            for (uint32_t g = 0; g < 2; ++g) {
                for (uint32_t r = 0; r < 2; ++r) {
                    size_t idx = ((static_cast<size_t>(b) * 2 + g) * 2 + r) * 4;
                    defaultIdentity[idx + 0] = static_cast<uint8_t>(r * 255);
                    defaultIdentity[idx + 1] = static_cast<uint8_t>(g * 255);
                    defaultIdentity[idx + 2] = static_cast<uint8_t>(b * 255);
                    defaultIdentity[idx + 3] = 255;
                }
            }
        }
        rgba8 = defaultIdentity.data();
    }
    state.lutSize = size;

    VkDeviceSize bufSize = static_cast<VkDeviceSize>(size) * size * size * 4;

    VkImageCreateInfo imgInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    imgInfo.imageType = VK_IMAGE_TYPE_3D;
    imgInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
    imgInfo.extent = {size, size, size};
    imgInfo.mipLevels = 1;
    imgInfo.arrayLayers = 1;
    imgInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imgInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imgInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    imgInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imgInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VKR(vkCreateImage(state.vkDevice, &imgInfo, nullptr, &state.lutImage));

    VkMemoryRequirements memReqs;
    vkGetImageMemoryRequirements(state.vkDevice, state.lutImage, &memReqs);

    VkPhysicalDeviceMemoryProperties memProps;
    vkGetPhysicalDeviceMemoryProperties(state.vkPhysicalDevice, &memProps);
    uint32_t memTypeIdx = UINT32_MAX;
    for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
        if ((memReqs.memoryTypeBits & (1u << i)) &&
            (memProps.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            memTypeIdx = i;
            break;
        }
    }
    if (memTypeIdx == UINT32_MAX) {
        for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
            if (memReqs.memoryTypeBits & (1u << i)) {
                memTypeIdx = i;
                break;
            }
        }
    }

    VkMemoryAllocateInfo allocInfo{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocInfo.allocationSize = memReqs.size;
    allocInfo.memoryTypeIndex = memTypeIdx;
    VKR(vkAllocateMemory(state.vkDevice, &allocInfo, nullptr, &state.lutMemory));
    VKR(vkBindImageMemory(state.vkDevice, state.lutImage, state.lutMemory, 0));

    // Staging buffer
    VkBuffer stagingBuf = VK_NULL_HANDLE;
    VkDeviceMemory stagingMem = VK_NULL_HANDLE;
    VkBufferCreateInfo bufInfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bufInfo.size = bufSize;
    bufInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bufInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VKR(vkCreateBuffer(state.vkDevice, &bufInfo, nullptr, &stagingBuf));

    VkMemoryRequirements stagingReqs;
    vkGetBufferMemoryRequirements(state.vkDevice, stagingBuf, &stagingReqs);
    uint32_t stagingTypeIdx = UINT32_MAX;
    const auto hostVisible = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
        if ((stagingReqs.memoryTypeBits & (1u << i)) &&
            ((memProps.memoryTypes[i].propertyFlags & hostVisible) == hostVisible)) {
            stagingTypeIdx = i;
            break;
        }
    }
    VkMemoryAllocateInfo stagingAlloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    stagingAlloc.allocationSize = stagingReqs.size;
    stagingAlloc.memoryTypeIndex = stagingTypeIdx;
    VKR(vkAllocateMemory(state.vkDevice, &stagingAlloc, nullptr, &stagingMem));
    VKR(vkBindBufferMemory(state.vkDevice, stagingBuf, stagingMem, 0));

    void* mapped = nullptr;
    VKR(vkMapMemory(state.vkDevice, stagingMem, 0, bufSize, 0, &mapped));
    memcpy(mapped, rgba8, static_cast<size_t>(bufSize));
    vkUnmapMemory(state.vkDevice, stagingMem);

    VkCommandBufferAllocateInfo cbAlloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbAlloc.commandPool = state.vkCommandPool;
    cbAlloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbAlloc.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VKR(vkAllocateCommandBuffers(state.vkDevice, &cbAlloc, &cmd));

    VkCommandBufferBeginInfo beginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VKR(vkBeginCommandBuffer(cmd, &beginInfo));

    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcAccessMask = 0;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.image = state.lutImage;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);

    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {size, size, size};
    vkCmdCopyBufferToImage(cmd, stagingBuf, state.lutImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);

    VKR(vkEndCommandBuffer(cmd));

    VkSubmitInfo submitInfo{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &cmd;
    VKR(vkQueueSubmit(state.vkQueue, 1, &submitInfo, VK_NULL_HANDLE));
    VKR(vkQueueWaitIdle(state.vkQueue));

    vkFreeCommandBuffers(state.vkDevice, state.vkCommandPool, 1, &cmd);
    vkDestroyBuffer(state.vkDevice, stagingBuf, nullptr);
    vkFreeMemory(state.vkDevice, stagingMem, nullptr);

    VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    viewInfo.image = state.lutImage;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_3D;
    viewInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
    viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VKR(vkCreateImageView(state.vkDevice, &viewInfo, nullptr, &state.lutImageView));

    // Update existing descriptor sets in both screens' frame caches
    for (VideoImageCache* cache : {&state.videoImageCache, &state.second.imageCache}) {
        for (auto& [buf, frame] : *cache) {
            if (frame.descriptorSet != VK_NULL_HANDLE) {
                VkDescriptorImageInfo lutDsInfo{};
                lutDsInfo.sampler = state.lutSampler;
                lutDsInfo.imageView = state.lutImageView;
                lutDsInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

                VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                write.dstSet = frame.descriptorSet;
                write.dstBinding = 1;
                write.descriptorCount = 1;
                write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                write.pImageInfo = &lutDsInfo;
                vkUpdateDescriptorSets(state.vkDevice, 1, &write, 0, nullptr);
            }
        }
    }

    // Update photo descriptor set if allocated
    if (state.photoDescriptorSet != VK_NULL_HANDLE) {
        VkDescriptorImageInfo lutDsInfo{};
        lutDsInfo.sampler = state.lutSampler;
        lutDsInfo.imageView = state.lutImageView;
        lutDsInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet = state.photoDescriptorSet;
        write.dstBinding = 1;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        write.pImageInfo = &lutDsInfo;
        vkUpdateDescriptorSets(state.vkDevice, 1, &write, 0, nullptr);
    }

    LOGI("3D LUT: uploaded %ux%ux%u texture (generation %llu)", size, size, size,
         static_cast<unsigned long long>(state.lutGeneration));
}

void CreateLutResources(AppState& state) {
    VkSamplerCreateInfo samplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    samplerInfo.magFilter = VK_FILTER_LINEAR;
    samplerInfo.minFilter = VK_FILTER_LINEAR;
    samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.maxLod = 0.0f;
    VKR(vkCreateSampler(state.vkDevice, &samplerInfo, nullptr, &state.lutSampler));

    UploadLut3DTexture(state, nullptr, 0);
}

void DestroyLutResources(AppState& state) {
    if (state.vkDevice == VK_NULL_HANDLE) return;
    if (state.lutImageView != VK_NULL_HANDLE) {
        vkDestroyImageView(state.vkDevice, state.lutImageView, nullptr);
        state.lutImageView = VK_NULL_HANDLE;
    }
    if (state.lutImage != VK_NULL_HANDLE) {
        vkDestroyImage(state.vkDevice, state.lutImage, nullptr);
        state.lutImage = VK_NULL_HANDLE;
    }
    if (state.lutMemory != VK_NULL_HANDLE) {
        vkFreeMemory(state.vkDevice, state.lutMemory, nullptr);
        state.lutMemory = VK_NULL_HANDLE;
    }
    if (state.lutSampler != VK_NULL_HANDLE) {
        vkDestroySampler(state.vkDevice, state.lutSampler, nullptr);
        state.lutSampler = VK_NULL_HANDLE;
    }
}

void UpdateLut(AppState& state) {
    if (get_video_lut_generation == nullptr) {
        return;
    }
    uint64_t gen = get_video_lut_generation();
    if (gen == state.lutGeneration) {
        return;
    }
    state.lutGeneration = gen;

    uint32_t size = 0;
    std::vector<uint8_t> lutData;
    if (copy_video_lut_rgba8 != nullptr) {
        int32_t byteCount = copy_video_lut_rgba8(nullptr, 0, &size);
        if (byteCount > 0 && size >= 2) {
            lutData.resize(static_cast<size_t>(byteCount));
            int32_t copied = copy_video_lut_rgba8(lutData.data(), lutData.size(), &size);
            if (copied <= 0) {
                lutData.clear();
                size = 0;
            }
        }
    }

    UploadLut3DTexture(state, lutData.empty() ? nullptr : lutData.data(), size);
}

// Estagio 3: cria VkSamplerYcbcrConversion + sampler imutavel + descriptor
// set layout + descriptor pool + pipeline de video com textura YCbCr.
//
// At startup no AHardwareBuffer exists yet, so `key` is a placeholder
// (StartupYcbcrKey) that only gives the dependent pipelines a valid
// layout; the first imported frame rebuilds everything with its own key
// (RebuildYcbcrPipelines). The conversion's sampler is immutable in the
// descriptor set layout, as the spec requires for Y'CbCr sampling.
//
// Risco documentado (VULKAN-MIGRATION-PLAN.md, Estagio 3): se o driver do
// Quest 3 nao suportar o formato exato que o MediaCodec produz via
// VkSamplerYcbcrConversion, esta funcao pode falhar ou produzir artefatos
// de cor. A validacao em hardware e o ponto critico deste estagio.
void CreateYcbcrAndVideoPipeline(AppState& state, const vrplayer::YcbcrFormatKey& key) {
    // --- VkSamplerYcbcrConversion ---
    VkExternalFormatANDROID externalFormat{};
    VkSamplerYcbcrConversionCreateInfo ycbcrInfo{};
    vrplayer::PopulateYcbcrConversionCreateInfo(key, ycbcrInfo, externalFormat);

    // vkCreateSamplerYcbcrConversion foi promovida para core no Vulkan 1.1,
    // mas a libvulkan.so do NDK Android 26 pode nao a exportar diretamente.
    // Carregar via vkGetDeviceProcAddr e o caminho seguro (mesmo padrao usado
    // para vkGetAndroidHardwareBufferPropertiesANDROID abaixo).
    auto pfnCreateYcbcrConversion =
        reinterpret_cast<PFN_vkCreateSamplerYcbcrConversion>(
            vkGetDeviceProcAddr(state.vkDevice, "vkCreateSamplerYcbcrConversion"));
    if (!pfnCreateYcbcrConversion) {
        LOGE("vkCreateSamplerYcbcrConversion nao disponivel no device");
        std::abort();
    }
    VKR(pfnCreateYcbcrConversion(state.vkDevice, &ycbcrInfo, nullptr, &state.ycbcrConversion));

    // --- Sampler imutavel com YcbcrConversion embutida ---
    VkSamplerYcbcrConversionInfo conversionInfo{VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO};
    conversionInfo.conversion = state.ycbcrConversion;

    VkSamplerCreateInfo samplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    samplerInfo.pNext = &conversionInfo;
    samplerInfo.magFilter = key.chromaFilter;
    samplerInfo.minFilter = key.chromaFilter;
    samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VKR(vkCreateSampler(state.vkDevice, &samplerInfo, nullptr, &state.videoSampler));

    // --- Descriptor Set Layout (sampler imutavel obrigatorio para YCbCr em binding 0, sampler 3D lut em binding 1) ---
    VkDescriptorSetLayoutBinding bindings[2]{};
    bindings[0].binding = 0;
    bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[0].descriptorCount = 1;
    bindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    bindings[0].pImmutableSamplers = &state.videoSampler; // obrigatorio para YCbCr

    bindings[1].binding = 1;
    bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[1].descriptorCount = 1;
    bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    bindings[1].pImmutableSamplers = nullptr;

    VkDescriptorSetLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    layoutInfo.bindingCount = 2;
    layoutInfo.pBindings = bindings;
    VKR(vkCreateDescriptorSetLayout(
        state.vkDevice, &layoutInfo, nullptr, &state.videoDescriptorSetLayout));

    // --- Descriptor Pool (kVideoImageCacheLimit sets per screen's frame cache, 2 descriptors per set) ---
    VkDescriptorPoolSize poolSize{};
    poolSize.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    poolSize.descriptorCount = static_cast<uint32_t>(kVideoImageCacheLimit * vrplayer::kMaxScreens * 2);

    VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    poolInfo.maxSets = static_cast<uint32_t>(kVideoImageCacheLimit * vrplayer::kMaxScreens);
    poolInfo.poolSizeCount = 1;
    poolInfo.pPoolSizes = &poolSize;
    VKR(vkCreateDescriptorPool(state.vkDevice, &poolInfo, nullptr, &state.videoDescriptorPool));

    // --- Pipeline Layout (apenas push constant MVP, sem color) ---
    VkPushConstantRange videoPushRange{};
    videoPushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    videoPushRange.offset = 0;
    videoPushRange.size = sizeof(VideoPushConstants);

    VkPipelineLayoutCreateInfo videoLayoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    videoLayoutInfo.setLayoutCount = 1;
    videoLayoutInfo.pSetLayouts = &state.videoDescriptorSetLayout;
    videoLayoutInfo.pushConstantRangeCount = 1;
    videoLayoutInfo.pPushConstantRanges = &videoPushRange;
    VKR(vkCreatePipelineLayout(
        state.vkDevice, &videoLayoutInfo, nullptr, &state.videoPipelineLayout));

    // --- Pipeline Grafico de Video ---
    VkShaderModule vertModule =
        CreateShaderModule(state, kVideoVertSpirv, kVideoVertSpirv_size);
    VkShaderModule fragModule =
        CreateShaderModule(state, kVideoFragSpirv, kVideoFragSpirv_size);

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertModule;
    stages[0].pName = "main";
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragModule;
    stages[1].pName = "main";

    // Vertex buffer interleaved: XYZ (location=0) + UV (location=1)
    VkVertexInputBindingDescription vertBinding{};
    vertBinding.binding = 0;
    vertBinding.stride = sizeof(float) * 5;
    vertBinding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

    VkVertexInputAttributeDescription vertAttribs[2]{};
    vertAttribs[0].location = 0;
    vertAttribs[0].binding = 0;
    vertAttribs[0].format = VK_FORMAT_R32G32B32_SFLOAT;
    vertAttribs[0].offset = 0;
    vertAttribs[1].location = 1;
    vertAttribs[1].binding = 0;
    vertAttribs[1].format = VK_FORMAT_R32G32_SFLOAT;
    vertAttribs[1].offset = sizeof(float) * 3;

    VkPipelineVertexInputStateCreateInfo vertexInput{
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vertexInput.vertexBindingDescriptionCount = 1;
    vertexInput.pVertexBindingDescriptions = &vertBinding;
    vertexInput.vertexAttributeDescriptionCount = 2;
    vertexInput.pVertexAttributeDescriptions = vertAttribs;

    VkPipelineInputAssemblyStateCreateInfo inputAssembly{
        VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;

    VkPipelineViewportStateCreateInfo viewportState{
        VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewportState.viewportCount = 1;
    viewportState.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo rasterizer{
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rasterizer.polygonMode = VK_POLYGON_MODE_FILL;
    rasterizer.cullMode = VK_CULL_MODE_NONE;
    rasterizer.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rasterizer.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo multisample{
        VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = state.msaaSamples;

    VkPipelineColorBlendAttachmentState blendAttachment{};
    blendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                      VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    blendAttachment.blendEnable = VK_FALSE;

    VkPipelineColorBlendStateCreateInfo colorBlend{
        VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    colorBlend.attachmentCount = 1;
    colorBlend.pAttachments = &blendAttachment;

    VkDynamicState dynamicStates[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamicState{
        VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamicState.dynamicStateCount = static_cast<uint32_t>(std::size(dynamicStates));
    dynamicState.pDynamicStates = dynamicStates;

    VkPipelineDepthStencilStateCreateInfo depthStencil{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    depthStencil.depthTestEnable = VK_TRUE;
    depthStencil.depthWriteEnable = VK_TRUE;
    depthStencil.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;

    VkGraphicsPipelineCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pipelineInfo.stageCount = 2;
    pipelineInfo.pStages = stages;
    pipelineInfo.pVertexInputState = &vertexInput;
    pipelineInfo.pInputAssemblyState = &inputAssembly;
    pipelineInfo.pViewportState = &viewportState;
    pipelineInfo.pRasterizationState = &rasterizer;
    pipelineInfo.pMultisampleState = &multisample;
    pipelineInfo.pColorBlendState = &colorBlend;
    pipelineInfo.pDepthStencilState = &depthStencil;
    pipelineInfo.pDynamicState = &dynamicState;
    pipelineInfo.layout = state.videoPipelineLayout;
    pipelineInfo.renderPass = state.renderPass;
    pipelineInfo.subpass = 0;
    VKR(vkCreateGraphicsPipelines(
        state.vkDevice, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &state.videoPipeline));

    vkDestroyShaderModule(state.vkDevice, vertModule, nullptr);
    vkDestroyShaderModule(state.vkDevice, fragModule, nullptr);
}

// ===========================================================================
// Direct video composition layer
//
// Flat cinema video and equirect spheres are converted once per decoded frame into dedicated OpenXR swapchains that the
// compositor shows as quad, cylinder or equirect layers underneath the projection layer, so the picture is resampled once by the
// compositor instead of twice. The eye buffer only keeps a transparent hole where the screen is. The rules deciding
// when this path runs live in video_layer.h.
// ===========================================================================

// Frames a replaced swapchain is kept alive after its last submitted layer: the compositor may still read the
// last submitted frame, and xrDestroySwapchain must not race with it.
constexpr uint32_t kRetiredVideoLayerFrames = 3;

static bool IsSrgbSwapchainFormat(VkFormat format) {
    return format == VK_FORMAT_R8G8B8A8_SRGB || format == VK_FORMAT_B8G8R8A8_SRGB;
}

static void CreateVideoLayerRenderPass(AppState& state) {
    VideoLayerState& layer = state.videoLayer;

    VkAttachmentDescription color{};
    color.format = state.swapchainFormat;
    color.samples = VK_SAMPLE_COUNT_1_BIT;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; // every texel is written by the fullscreen strip
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    color.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    // OpenXR requires color swapchain images to be in this layout when they are released.
    color.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkAttachmentReference colorRef{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};

    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colorRef;

    VkSubpassDependency dependency{};
    dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
    dependency.dstSubpass = 0;
    dependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

    VkRenderPassCreateInfo info{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    info.attachmentCount = 1;
    info.pAttachments = &color;
    info.subpassCount = 1;
    info.pSubpasses = &subpass;
    info.dependencyCount = 1;
    info.pDependencies = &dependency;
    VKR(vkCreateRenderPass(state.vkDevice, &info, nullptr, &layer.renderPass));
}

// `setLayout` is the eye-buffer path's own: its sampler is immutable inside it (the video's Y'CbCr conversion, the
// photo's trilinear sampler). `mipmappedSrgbSource` is video_layer.frag's kMipmappedSrgbSource.
static void CreateVideoLayerConversionPipeline(AppState& state, VkDescriptorSetLayout setLayout,
                                               VkBool32 mipmappedSrgbSource, VkPipelineLayout& pipelineLayout,
                                               VkPipeline& pipeline) {
    VideoLayerState& layer = state.videoLayer;

    VkPushConstantRange pushRange{};
    pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    pushRange.size = sizeof(VideoLayerPushConstants);

    VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layoutInfo.setLayoutCount = 1;
    layoutInfo.pSetLayouts = &setLayout;
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges = &pushRange;
    VKR(vkCreatePipelineLayout(state.vkDevice, &layoutInfo, nullptr, &pipelineLayout));

    VkShaderModule vertModule = CreateShaderModule(state, kVideoLayerVertSpirv, kVideoLayerVertSpirv_size);
    VkShaderModule fragModule = CreateShaderModule(state, kVideoLayerFragSpirv, kVideoLayerFragSpirv_size);

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertModule;
    stages[0].pName = "main";
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragModule;
    stages[1].pName = "main";
    const VkSpecializationMapEntry specEntry{0, 0, sizeof(VkBool32)};
    VkSpecializationInfo specInfo{};
    specInfo.mapEntryCount = 1;
    specInfo.pMapEntries = &specEntry;
    specInfo.dataSize = sizeof(mipmappedSrgbSource);
    specInfo.pData = &mipmappedSrgbSource;
    stages[1].pSpecializationInfo = &specInfo;

    VkPipelineVertexInputStateCreateInfo vertexInput{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};

    VkPipelineInputAssemblyStateCreateInfo inputAssembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;

    VkPipelineViewportStateCreateInfo viewportState{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewportState.viewportCount = 1;
    viewportState.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo rasterizer{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rasterizer.polygonMode = VK_POLYGON_MODE_FILL;
    rasterizer.cullMode = VK_CULL_MODE_NONE;
    rasterizer.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rasterizer.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineColorBlendAttachmentState blendAttachment{};
    blendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                     VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

    VkPipelineColorBlendStateCreateInfo colorBlend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    colorBlend.attachmentCount = 1;
    colorBlend.pAttachments = &blendAttachment;

    VkDynamicState dynamicStates[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamicState{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamicState.dynamicStateCount = static_cast<uint32_t>(std::size(dynamicStates));
    dynamicState.pDynamicStates = dynamicStates;

    VkGraphicsPipelineCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pipelineInfo.stageCount = 2;
    pipelineInfo.pStages = stages;
    pipelineInfo.pVertexInputState = &vertexInput;
    pipelineInfo.pInputAssemblyState = &inputAssembly;
    pipelineInfo.pViewportState = &viewportState;
    pipelineInfo.pRasterizationState = &rasterizer;
    pipelineInfo.pMultisampleState = &multisample;
    pipelineInfo.pColorBlendState = &colorBlend;
    pipelineInfo.pDynamicState = &dynamicState;
    pipelineInfo.layout = pipelineLayout;
    pipelineInfo.renderPass = layer.renderPass;
    VKR(vkCreateGraphicsPipelines(state.vkDevice, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &pipeline));

    vkDestroyShaderModule(state.vkDevice, vertModule, nullptr);
    vkDestroyShaderModule(state.vkDevice, fragModule, nullptr);
}

static void DestroyVideoLayerConversionPipeline(AppState& state, VkPipelineLayout& pipelineLayout,
                                                VkPipeline& pipeline) {
    if (pipeline != VK_NULL_HANDLE) {
        vkDestroyPipeline(state.vkDevice, pipeline, nullptr);
        pipeline = VK_NULL_HANDLE;
    }
    if (pipelineLayout != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(state.vkDevice, pipelineLayout, nullptr);
        pipelineLayout = VK_NULL_HANDLE;
    }
}

// Draws the screen geometry (flat quad or curved mesh, which share the interleaved position+UV buffers) as
// (0,0,0,0) with the eye buffer's depth test, so the environment still occludes it and the layer behind shows through.
static void CreateVideoLayerHolePipeline(AppState& state) {
    VkShaderModule vertModule = CreateShaderModule(state, kQuadVertSpirv, kQuadVertSpirv_size);
    VkShaderModule fragModule = CreateShaderModule(state, kQuadFragSpirv, kQuadFragSpirv_size);

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertModule;
    stages[0].pName = "main";
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragModule;
    stages[1].pName = "main";

    VkVertexInputBindingDescription binding{};
    binding.stride = sizeof(float) * 5;
    binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

    VkVertexInputAttributeDescription position{};
    position.format = VK_FORMAT_R32G32B32_SFLOAT;

    VkPipelineVertexInputStateCreateInfo vertexInput{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vertexInput.vertexBindingDescriptionCount = 1;
    vertexInput.pVertexBindingDescriptions = &binding;
    vertexInput.vertexAttributeDescriptionCount = 1;
    vertexInput.pVertexAttributeDescriptions = &position;

    VkPipelineInputAssemblyStateCreateInfo inputAssembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;

    VkPipelineViewportStateCreateInfo viewportState{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewportState.viewportCount = 1;
    viewportState.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo rasterizer{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rasterizer.polygonMode = VK_POLYGON_MODE_FILL;
    rasterizer.cullMode = VK_CULL_MODE_NONE;
    rasterizer.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rasterizer.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = state.msaaSamples;

    // Blending stays off: the hole must replace the destination, not mix with it.
    VkPipelineColorBlendAttachmentState blendAttachment{};
    blendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                     VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

    VkPipelineColorBlendStateCreateInfo colorBlend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    colorBlend.attachmentCount = 1;
    colorBlend.pAttachments = &blendAttachment;

    VkDynamicState dynamicStates[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamicState{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamicState.dynamicStateCount = static_cast<uint32_t>(std::size(dynamicStates));
    dynamicState.pDynamicStates = dynamicStates;

    VkPipelineDepthStencilStateCreateInfo depthStencil{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    depthStencil.depthTestEnable = VK_TRUE;
    depthStencil.depthWriteEnable = VK_TRUE;
    depthStencil.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;

    VkGraphicsPipelineCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pipelineInfo.stageCount = 2;
    pipelineInfo.pStages = stages;
    pipelineInfo.pVertexInputState = &vertexInput;
    pipelineInfo.pInputAssemblyState = &inputAssembly;
    pipelineInfo.pViewportState = &viewportState;
    pipelineInfo.pRasterizationState = &rasterizer;
    pipelineInfo.pMultisampleState = &multisample;
    pipelineInfo.pColorBlendState = &colorBlend;
    pipelineInfo.pDepthStencilState = &depthStencil;
    pipelineInfo.pDynamicState = &dynamicState;
    pipelineInfo.layout = state.pipelineLayout;
    pipelineInfo.renderPass = state.renderPass;
    VKR(vkCreateGraphicsPipelines(
        state.vkDevice, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &state.videoLayer.holePipeline));

    vkDestroyShaderModule(state.vkDevice, vertModule, nullptr);
    vkDestroyShaderModule(state.vkDevice, fragModule, nullptr);
}

// The layer path needs an sRGB swapchain: the conversion shader linearizes for the hardware sRGB encode, exactly like
// the eye buffer path. Without one the feature stays unavailable and video keeps using the eye buffer.
void CreateVideoLayerResources(AppState& state) {
    VideoLayerState& layer = state.videoLayer;
    if (!IsSrgbSwapchainFormat(state.swapchainFormat)) {
        LOGW("Direct video layer unavailable: the swapchain format %d is not sRGB", state.swapchainFormat);
        return;
    }

    XrSystemProperties systemProperties{XR_TYPE_SYSTEM_PROPERTIES};
    OXR(xrGetSystemProperties(state.instance, state.systemId, &systemProperties));
    layer.maxWidth = systemProperties.graphicsProperties.maxSwapchainImageWidth;
    layer.maxHeight = systemProperties.graphicsProperties.maxSwapchainImageHeight;

    CreateVideoLayerRenderPass(state);
    CreateVideoLayerConversionPipeline(state, state.videoDescriptorSetLayout, VK_FALSE, layer.pipelineLayout,
                                       layer.pipeline);
    CreateVideoLayerConversionPipeline(state, state.photoDescriptorSetLayout, VK_TRUE, layer.photoPipelineLayout,
                                       layer.photoPipeline);
    CreateVideoLayerHolePipeline(state);

    VkCommandBufferAllocateInfo allocInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    allocInfo.commandPool = state.vkCommandPool;
    allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocInfo.commandBufferCount = AppState::kMaxFramesInFlight;
    VKR(vkAllocateCommandBuffers(state.vkDevice, &allocInfo, state.videoLayerCommandBuffers));

    layer.available = true;
    LOGI("Direct video layer ready (runtime swapchain limit %ux%u)", layer.maxWidth, layer.maxHeight);
}

static void DestroyVideoLayerChain(AppState& state, EyeSwapchain& chain) {
    for (VkFramebuffer framebuffer : chain.framebuffers) {
        if (framebuffer != VK_NULL_HANDLE) vkDestroyFramebuffer(state.vkDevice, framebuffer, nullptr);
    }
    for (VkImageView view : chain.imageViews) {
        if (view != VK_NULL_HANDLE) vkDestroyImageView(state.vkDevice, view, nullptr);
    }
    if (chain.handle != XR_NULL_HANDLE) xrDestroySwapchain(chain.handle);
    chain = EyeSwapchain{};
}

static bool CreateVideoLayerChain(AppState& state, EyeSwapchain& chain, const vrplayer::VideoLayerExtent& extent) {
    XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    info.format = static_cast<int64_t>(state.swapchainFormat);
    info.sampleCount = 1;
    info.width = extent.width;
    info.height = extent.height;
    info.faceCount = 1;
    info.arraySize = 1;
    info.mipCount = 1;

    XrSwapchain handle = XR_NULL_HANDLE;
    const XrResult created = xrCreateSwapchain(state.session, &info, &handle);
    if (XR_FAILED(created)) {
        LOGW("Direct video layer: xrCreateSwapchain %ux%u failed (%d)", extent.width, extent.height, created);
        return false;
    }
    chain.handle = handle;
    chain.width = static_cast<int32_t>(extent.width);
    chain.height = static_cast<int32_t>(extent.height);

    uint32_t imageCount = 0;
    OXR(xrEnumerateSwapchainImages(chain.handle, 0, &imageCount, nullptr));
    chain.images.assign(imageCount, XrSwapchainImageVulkanKHR{XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
    OXR(xrEnumerateSwapchainImages(
        chain.handle, imageCount, &imageCount, reinterpret_cast<XrSwapchainImageBaseHeader*>(chain.images.data())));

    chain.imageViews.assign(imageCount, VK_NULL_HANDLE);
    chain.framebuffers.assign(imageCount, VK_NULL_HANDLE);
    for (uint32_t i = 0; i < imageCount; i++) {
        VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        viewInfo.image = chain.images[i].image;
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format = state.swapchainFormat;
        viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        viewInfo.subresourceRange.levelCount = 1;
        viewInfo.subresourceRange.layerCount = 1;
        VKR(vkCreateImageView(state.vkDevice, &viewInfo, nullptr, &chain.imageViews[i]));

        VkFramebufferCreateInfo fbInfo{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fbInfo.renderPass = state.videoLayer.renderPass;
        fbInfo.attachmentCount = 1;
        fbInfo.pAttachments = &chain.imageViews[i];
        fbInfo.width = extent.width;
        fbInfo.height = extent.height;
        fbInfo.layers = 1;
        VKR(vkCreateFramebuffer(state.vkDevice, &fbInfo, nullptr, &chain.framebuffers[i]));
    }
    return true;
}

// Forgets what the layer swapchains hold, so nothing is submitted until a frame is converted again. The swapchains
// themselves are kept: used when playback stops, a new video starts or the session stops.
void InvalidateVideoLayerImages(AppState& state) {
    VideoLayerState& layer = state.videoLayer;
    layer.hasConverted = false;
    std::fill(std::begin(layer.released), std::end(layer.released), false);
}

// Replaces the swapchains without destroying them: the last submitted frame can still reference them.
static void RetireVideoLayerChains(AppState& state) {
    VideoLayerState& layer = state.videoLayer;
    for (uint32_t i = 0; i < layer.chainCount; i++) {
        layer.retired.push_back({std::move(layer.chains[i]), kRetiredVideoLayerFrames});
        layer.chains[i] = EyeSwapchain{};
    }
    layer.chainCount = 0;
    layer.extent = {};
    InvalidateVideoLayerImages(state);
}

// Called once per submitted frame. A retired swapchain is destroyed only after the frames it may still appear in have
// passed and the GPU is done with its images, as for the environment swap.
static void DestroyExpiredVideoLayerChains(AppState& state) {
    VideoLayerState& layer = state.videoLayer;
    if (layer.retired.empty()) return;
    bool anyExpired = false;
    for (auto& entry : layer.retired) {
        if (entry.framesLeft > 0) entry.framesLeft--;
        anyExpired = anyExpired || entry.framesLeft == 0;
    }
    if (!anyExpired) return;
    WaitForAllFences(state);
    for (auto it = layer.retired.begin(); it != layer.retired.end();) {
        if (it->framesLeft == 0) {
            DestroyVideoLayerChain(state, it->chain);
            it = layer.retired.erase(it);
        } else {
            ++it;
        }
    }
}

// What the direct layer shows: the decoded video frame, or the photo.
struct VideoLayerSource {
    // Null for the photo: it is no MediaCodec buffer to acquire, and its upload left it in SHADER_READ_ONLY_OPTIMAL.
    const VideoFrame* frame = nullptr;
    ScreenMode mode = ScreenMode::Flat2D;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
    VkDescriptorSet descriptorSet = VK_NULL_HANDLE;
    uint32_t textureWidth = 0;
    uint32_t textureHeight = 0;
    vrplayer::VideoCropUv cropUv;
    uint32_t visibleWidth = 0;
    uint32_t visibleHeight = 0;
    float displayAspect = vrplayer::kDefaultAspectRatio;
    // The flat screen as shown now, in meters: the size the quad/cylinder layer is submitted with.
    float screenWidth = 0.0f;
    float screenHeight = 0.0f;
    uint64_t serial = 0;
    AHardwareBuffer* buffer = nullptr;
};

static VideoLayerSource VideoLayerSourceForFrame(const AppState& state, const VideoFrame& frame) {
    VideoLayerSource source;
    source.frame = &frame;
    source.mode = state.screenMode;
    source.pipeline = state.videoLayer.pipeline;
    source.pipelineLayout = state.videoLayer.pipelineLayout;
    source.descriptorSet = frame.descriptorSet;
    source.textureWidth = frame.width;
    source.textureHeight = frame.height;
    source.cropUv = state.videoCropUv;
    source.visibleWidth = state.videoCrop.Width();
    source.visibleHeight = state.videoCrop.Height();
    source.displayAspect = VideoContentAspect(state);
    source.screenWidth = state.screenScaleX;
    source.screenHeight = state.screenScaleY;
    source.serial = state.videoFrameSerial;
    source.buffer = state.lastVideoBuffer;
    return source;
}

static VideoLayerSource VideoLayerSourceForPhoto(const AppState& state, const vrplayer::PhotoPlacement& placement) {
    VideoLayerSource source;
    source.mode = state.photoScreenMode;
    source.pipeline = state.videoLayer.photoPipeline;
    source.pipelineLayout = state.videoLayer.photoPipelineLayout;
    source.descriptorSet = state.photoDescriptorSet;
    source.textureWidth = state.photoTexWidth;
    source.textureHeight = state.photoTexHeight;
    source.visibleWidth = state.photoWidth;
    source.visibleHeight = state.photoHeight;
    source.displayAspect =
        vrplayer::CalculateContentAspectRatio(state.photoWidth, state.photoHeight, state.photoScreenMode);
    source.screenWidth = placement.width;
    source.screenHeight = placement.height;
    source.serial = state.photoGeneration;
    return source;
}

// Makes sure swapchains of the right size and count exist for the source. They are recreated when the number of
// layers changes or when vrplayer::ChooseVideoLayerExtent moves the per-eye size past its threshold.
static bool PrepareVideoLayerChains(
    AppState& state, const VideoLayerSource& source, vrplayer::VideoLayerLayout layout, bool perEye) {
    VideoLayerState& layer = state.videoLayer;
    if (!layer.available) return false;

    const vrplayer::VideoLayerExtent full = vrplayer::ComputeVideoLayerExtent(
        source.visibleWidth, source.visibleHeight, layout, layer.maxWidth, layer.maxHeight);
    vrplayer::VideoLayerExtent extent = full;
    if (!vrplayer::IsEquirectVideoLayerMode(source.mode)) {
        // The user can resize the screen, pull it closer, or zoom the photo while it is shown.
        const float distance = std::fabs(state.screenPosition.z) > 0.1f ? std::fabs(state.screenPosition.z) : 2.4f;
        const float screenW = source.screenWidth > 0.1f ? source.screenWidth : vrplayer::kDefaultBaseScreenWidth;
        const float screenH = source.screenHeight > 0.1f ? source.screenHeight : vrplayer::kDefaultBaseScreenHeight;
        extent = vrplayer::ComputeFlatVideoLayerExtent(source.visibleWidth, source.visibleHeight, layout,
                                                       layer.maxWidth, layer.maxHeight, screenW, screenH, distance,
                                                       source.displayAspect);
    }
    if (extent.width == 0 || extent.height == 0) return false;

    const uint32_t wantedCount = perEye ? kEyeCount : 1;
    const bool chainsMatch = layer.chainCount == wantedCount;
    extent = vrplayer::ChooseVideoLayerExtent(chainsMatch ? layer.extent : vrplayer::VideoLayerExtent{},
                                              layer.fullExtent, extent, full);
    if (chainsMatch && extent == layer.extent) {
        layer.fullExtent = full;
        return true;
    }
    if (layer.failedChainCount == wantedCount &&
        vrplayer::ChooseVideoLayerExtent(layer.failedExtent, layer.failedFullExtent, extent, full) ==
            layer.failedExtent) {
        return false;
    }

    RetireVideoLayerChains(state);
    for (uint32_t i = 0; i < wantedCount; i++) {
        if (!CreateVideoLayerChain(state, layer.chains[i], extent)) {
            DestroyVideoLayerChain(state, layer.chains[i]);
            for (uint32_t j = 0; j < i; j++) DestroyVideoLayerChain(state, layer.chains[j]);
            layer.failedChainCount = wantedCount;
            layer.failedExtent = extent;
            layer.failedFullExtent = full;
            return false;
        }
    }
    layer.chainCount = wantedCount;
    layer.extent = extent;
    layer.fullExtent = full;
    layer.failedChainCount = 0;
    LOGI("Direct video layer: %u swapchain(s) %ux%u for a %ux%u %s", wantedCount, extent.width, extent.height,
         source.textureWidth, source.textureHeight, source.frame != nullptr ? "decoded frame" : "photo");
    return true;
}

// Converts the source into the layer swapchains when it, or anything its conversion depends on, changed since the
// last conversion. Between conversions nothing is acquired: the compositor keeps composing the last released image.
// Returns whether the layers hold a valid image to reference.
static bool UpdateVideoLayerImages(AppState& state, const VideoLayerSource& source, vrplayer::VideoLayerLayout layout) {
    VideoLayerState& layer = state.videoLayer;
    const bool photo = source.frame == nullptr;

    // Same exclusion as stereo.frag: the 180-degree crop makes the SGSR1 neighbours diverge on Adreno.
    const bool hemisphereMode = (GetStereoParams(source.mode, 0).polar180 & 0xFF) != 0;
    const float sharpness = (photo || hemisphereMode) ? 0.0f : state.upscalingSharpness;

    VideoLayerConversionKey key;
    key.photo = photo;
    key.frameSerial = source.serial;
    key.layout = layout;
    key.buffer = source.buffer;
    key.swapEyes = get_swap_eyes() != 0;
    key.monoView = get_mono_view() != 0;
    key.sharpness = sharpness;
    // A photo is SDR and keeps its colors, as RecordPhotoFrame draws it.
    key.isHdr = photo ? 0 : state.isHdr;
    key.colorTemperature = photo ? 6500.0f : (get_night_mode_enabled() ? -3000.0f : get_color_temperature());
    key.hdrLuminance = photo ? 1.0f : get_hdr_luminance();
    key.lutGeneration = state.lutGeneration;
    for (uint32_t i = 0; i < layer.chainCount; i++) key.chains[i] = layer.chains[i].handle;

    bool allReleased = layer.chainCount > 0;
    for (uint32_t i = 0; i < layer.chainCount; i++) allReleased = allReleased && layer.released[i];
    if (allReleased && layer.hasConverted && layer.convertedKey == key) {
        return true;
    }

    uint32_t imageIndices[kEyeCount] = {};
    for (uint32_t i = 0; i < layer.chainCount; i++) {
        XrSwapchainImageAcquireInfo acquireInfo{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        OXR(xrAcquireSwapchainImage(layer.chains[i].handle, &acquireInfo, &imageIndices[i]));
        XrSwapchainImageWaitInfo waitInfo{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        waitInfo.timeout = XR_INFINITE_DURATION;
        OXR(xrWaitSwapchainImage(layer.chains[i].handle, &waitInfo));
    }

    VkCommandBuffer cmd = state.videoLayerCommandBuffers[state.currentFrameIndex];
    VKR(vkResetCommandBuffer(cmd, 0));
    VkCommandBufferBeginInfo beginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VKR(vkBeginCommandBuffer(cmd, &beginInfo));

    if (!photo) {
        // MediaCodec fills the AHardwareBuffer outside the Vulkan queue, same acquire as the eye buffer path.
        VkImageMemoryBarrier imgBarrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        imgBarrier.srcAccessMask = VK_ACCESS_NONE;
        imgBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        imgBarrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        imgBarrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        imgBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
        imgBarrier.dstQueueFamilyIndex = state.vkQueueFamilyIndex;
        imgBarrier.image = source.frame->image;
        imgBarrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0,
                             nullptr, 0, nullptr, 1, &imgBarrier);
    }

    const float texelWidth = source.textureWidth > 0 ? 1.0f / static_cast<float>(source.textureWidth) : 0.0f;
    const float texelHeight = source.textureHeight > 0 ? 1.0f / static_cast<float>(source.textureHeight) : 0.0f;

    for (uint32_t i = 0; i < layer.chainCount; i++) {
        EyeSwapchain& chain = layer.chains[i];
        const VkExtent2D extent{static_cast<uint32_t>(chain.width), static_cast<uint32_t>(chain.height)};

        VkRenderPassBeginInfo passBegin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        passBegin.renderPass = layer.renderPass;
        passBegin.framebuffer = chain.framebuffers[imageIndices[i]];
        passBegin.renderArea.extent = extent;
        vkCmdBeginRenderPass(cmd, &passBegin, VK_SUBPASS_CONTENTS_INLINE);

        VkViewport viewport{0.0f, 0.0f, static_cast<float>(extent.width), static_cast<float>(extent.height), 0.0f, 1.0f};
        vkCmdSetViewport(cmd, 0, 1, &viewport);
        VkRect2D scissor{{0, 0}, extent};
        vkCmdSetScissor(cmd, 0, 1, &scissor);

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, source.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, source.pipelineLayout, 0, 1,
                                &source.descriptorSet, 0, nullptr);

        // The mono view forces the left half to both eyes; GetStereoParams already folds that in.
        const StereoParams eyeParams = GetStereoParams(source.mode, static_cast<int>(i));
        const vrplayer::VideoLayerCrop crop =
            vrplayer::ComputeEyeCrop(layout, eyeParams.eyeIndex, eyeParams.swapEyes != 0, source.cropUv);
        VideoLayerPushConstants pc{};
        CopyVideoCrop(source.cropUv, pc.videoCrop);
        pc.uvOffset[0] = crop.offsetU;
        pc.uvOffset[1] = crop.offsetV;
        pc.uvScale[0] = crop.scaleU;
        pc.uvScale[1] = crop.scaleV;
        pc.sharpness = sharpness;
        pc.texelWidth = texelWidth;
        pc.texelHeight = texelHeight;
        pc.isHdr = key.isHdr;
        pc.colorTemperature = key.colorTemperature;
        pc.hdrLuminance = key.hdrLuminance;
        vkCmdPushConstants(cmd, source.pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                           sizeof(pc), &pc);

        vkCmdDraw(cmd, 4, 1, 0, 0);
        CountDrawCall(4);
        vkCmdEndRenderPass(cmd);
    }
    VKR(vkEndCommandBuffer(cmd));

    // Submitted before the release: the runtime orders its use of the image after this queue submission.
    VkSubmitInfo submitInfo{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &cmd;
    VKR(vkQueueSubmit(state.vkQueue, 1, &submitInfo, VK_NULL_HANDLE));

    for (uint32_t i = 0; i < layer.chainCount; i++) {
        XrSwapchainImageReleaseInfo releaseInfo{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        OXR(xrReleaseSwapchainImage(layer.chains[i].handle, &releaseInfo));
        layer.released[i] = true;
    }
    layer.convertedKey = key;
    layer.hasConverted = true;
    return true;
}

static void DestroyVideoLayerResources(AppState& state) {
    VideoLayerState& layer = state.videoLayer;
    for (uint32_t i = 0; i < layer.chainCount; i++) DestroyVideoLayerChain(state, layer.chains[i]);
    layer.chainCount = 0;
    for (auto& entry : layer.retired) DestroyVideoLayerChain(state, entry.chain);
    layer.retired.clear();
    InvalidateVideoLayerImages(state);

    if (layer.holePipeline != VK_NULL_HANDLE) {
        vkDestroyPipeline(state.vkDevice, layer.holePipeline, nullptr);
        layer.holePipeline = VK_NULL_HANDLE;
    }
    DestroyVideoLayerConversionPipeline(state, layer.pipelineLayout, layer.pipeline);
    DestroyVideoLayerConversionPipeline(state, layer.photoPipelineLayout, layer.photoPipeline);
    if (layer.renderPass != VK_NULL_HANDLE) {
        vkDestroyRenderPass(state.vkDevice, layer.renderPass, nullptr);
        layer.renderPass = VK_NULL_HANDLE;
    }
    layer.available = false;
}

// ===========================================================================
// ESTÁGIO 4 — Pipeline de UI/controles (RGBA8888 com alpha blending)
// Equivalente ao bloco GLES (vr_player_app.cpp:858-934): AImageReader cria
// uma ANativeWindow que o Kotlin usa como Surface de um VirtualDisplay/
// Presentation. A cada frame, AImageReader_acquireLatestImage retorna o
// AHardwareBuffer mais recente, que e importado como VkImage RGBA8888
// (nao YCbCr — muito mais simples que o Estagio 3).
// ===========================================================================

// Cria um VkImage RGBA8888 vazio de dadas dimensoes, com layout UNDEFINED.
// Usado para alocar as texturas de UI/controles antes do primeiro frame.
static void CreateUiImage(AppState& state, uint32_t width, uint32_t height,
                          VkImage& outImage, VkDeviceMemory& outMemory, VkImageView& outView,
                          VkFormat format = VK_FORMAT_R8G8B8A8_UNORM,
                          uint32_t mipLevels = 1) {
    VkImageCreateInfo imgInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    imgInfo.imageType   = VK_IMAGE_TYPE_2D;
    imgInfo.format      = format;
    imgInfo.extent      = {width, height, 1};
    imgInfo.mipLevels   = mipLevels;
    imgInfo.arrayLayers = 1;
    imgInfo.samples     = VK_SAMPLE_COUNT_1_BIT;
    imgInfo.tiling      = VK_IMAGE_TILING_OPTIMAL;
    imgInfo.usage       = (mipLevels > 1)
        ? (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT)
        : (VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    VKR(vkCreateImage(state.vkDevice, &imgInfo, nullptr, &outImage));

    VkMemoryRequirements memReqs;
    vkGetImageMemoryRequirements(state.vkDevice, outImage, &memReqs);

    VkPhysicalDeviceMemoryProperties memProps;
    vkGetPhysicalDeviceMemoryProperties(state.vkPhysicalDevice, &memProps);
    uint32_t memTypeIdx = UINT32_MAX;
    for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
        if ((memReqs.memoryTypeBits & (1u << i)) &&
            (memProps.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            memTypeIdx = i; break;
        }
    }

    VkMemoryAllocateInfo allocInfo{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocInfo.allocationSize  = memReqs.size;
    allocInfo.memoryTypeIndex = memTypeIdx;
    VKR(vkAllocateMemory(state.vkDevice, &allocInfo, nullptr, &outMemory));
    VKR(vkBindImageMemory(state.vkDevice, outImage, outMemory, 0));

    VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    viewInfo.image    = outImage;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format   = format;
    viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    viewInfo.subresourceRange.levelCount = mipLevels;
    viewInfo.subresourceRange.layerCount = 1;
    VKR(vkCreateImageView(state.vkDevice, &viewInfo, nullptr, &outView));
}

// The panel AImageReaders only allow 2 acquired images, so a copied frame must go back to its reader as soon as the
// GPU copy finishes. Holding it until its swapchain slot is reacquired keeps up to one image per slot (3), starving
// the reader: acquireLatestImage then fails forever and the panel freezes on its first (blank) frame.
static void ReleaseCompletedPanelImages(AppState& state, EyeSwapchain& chain) {
    for (size_t i = 0; i < chain.pendingImages.size(); i++) {
        if (chain.pendingImages[i] == nullptr) continue;
        const VkFence fence = (i < chain.copyFences.size()) ? chain.copyFences[i] : VK_NULL_HANDLE;
        if (fence != VK_NULL_HANDLE && vkGetFenceStatus(state.vkDevice, fence) != VK_SUCCESS) continue;
        AImage_delete(chain.pendingImages[i]);
        chain.pendingImages[i] = nullptr;
    }
}

// R-01 & R-06: Atualiza o swapchain OpenXR do painel a partir de um AHardwareBuffer
// usando importacao direta como VkImage externa e copia por GPU (zero-copy),
// eliminando lock de CPU, memcpy e vkQueueWaitIdle via fences por slot (Issue #151).
static bool UpdatePanelSwapchainFromHwb(AppState& state, EyeSwapchain& panelChain,
                                        AHardwareBuffer* hwb, uint32_t width, uint32_t height,
                                        AImage* image = nullptr) {
    if (!hwb || panelChain.handle == XR_NULL_HANDLE) return false;

    // 1. Obter ou importar VkImage vinculada ao AHardwareBuffer
    auto it = state.uiHwbCache.find(hwb);
    if (it == state.uiHwbCache.end()) {
        auto pfnGetProperties = reinterpret_cast<PFN_vkGetAndroidHardwareBufferPropertiesANDROID>(
            vkGetDeviceProcAddr(state.vkDevice, "vkGetAndroidHardwareBufferPropertiesANDROID"));
        if (!pfnGetProperties) {
            LOGE("vkGetAndroidHardwareBufferPropertiesANDROID nao disponivel para UI");
            return false;
        }

        VkAndroidHardwareBufferFormatPropertiesANDROID formatProps{
            VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID};
        VkAndroidHardwareBufferPropertiesANDROID hwbProps{
            VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID};
        hwbProps.pNext = &formatProps;

        if (pfnGetProperties(state.vkDevice, hwb, &hwbProps) != VK_SUCCESS) {
            LOGE("vkGetAndroidHardwareBufferPropertiesANDROID falhou para UI");
            return false;
        }

        VkExternalMemoryImageCreateInfo extMemInfo{
            VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
        extMemInfo.handleTypes =
            VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;

        AHardwareBuffer_Desc hwbDesc{};
        AHardwareBuffer_describe(hwb, &hwbDesc);

        VkImageCreateInfo imgInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        imgInfo.pNext = &extMemInfo;
        imgInfo.imageType = VK_IMAGE_TYPE_2D;
        imgInfo.format = (formatProps.format != VK_FORMAT_UNDEFINED) ? formatProps.format : VK_FORMAT_R8G8B8A8_UNORM;
        imgInfo.extent = {hwbDesc.width, hwbDesc.height, 1};
        imgInfo.mipLevels = 1;
        imgInfo.arrayLayers = 1;
        imgInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imgInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        imgInfo.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        imgInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        imgInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        AppState::ImportedUiHwb imported{};
        if (vkCreateImage(state.vkDevice, &imgInfo, nullptr, &imported.image) != VK_SUCCESS) {
            LOGE("vkCreateImage para UI AHardwareBuffer falhou");
            return false;
        }

        VkImportAndroidHardwareBufferInfoANDROID importInfo{
            VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID};
        importInfo.buffer = hwb;

        VkMemoryDedicatedAllocateInfo dedicatedAlloc{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        dedicatedAlloc.pNext = &importInfo;
        dedicatedAlloc.image = imported.image;

        VkMemoryAllocateInfo memAlloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        memAlloc.pNext = &dedicatedAlloc;
        memAlloc.allocationSize = hwbProps.allocationSize;
        memAlloc.memoryTypeIndex = FindMemoryType(state, hwbProps.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

        if (vkAllocateMemory(state.vkDevice, &memAlloc, nullptr, &imported.memory) != VK_SUCCESS) {
            LOGE("vkAllocateMemory para UI AHardwareBuffer falhou");
            vkDestroyImage(state.vkDevice, imported.image, nullptr);
            return false;
        }
        vkBindImageMemory(state.vkDevice, imported.image, imported.memory, 0);
        state.uiHwbCache[hwb] = imported;
        it = state.uiHwbCache.find(hwb);
    }

    VkImage srcImage = it->second.image;

    // 2. Adquirir próxima imagem do swapchain OpenXR do painel
    XrSwapchainImageAcquireInfo acqInfo{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    uint32_t imageIndex = 0;
    if (xrAcquireSwapchainImage(panelChain.handle, &acqInfo, &imageIndex) != XR_SUCCESS) {
        LOGE("xrAcquireSwapchainImage falhou para painel de UI");
        return false;
    }

    XrSwapchainImageWaitInfo waitInfo{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    waitInfo.timeout = XR_INFINITE_DURATION;
    if (xrWaitSwapchainImage(panelChain.handle, &waitInfo) != XR_SUCCESS) {
        LOGE("xrWaitSwapchainImage falhou para painel de UI");
        return false;
    }

    VkImage dstImage = panelChain.images[imageIndex].image;

    // Wait on the fence of the slot before reusing its command buffer or dropping its previous pending image (P-03).
    if (imageIndex < panelChain.copyFences.size() && panelChain.copyFences[imageIndex] != VK_NULL_HANDLE) {
        VKR(vkWaitForFences(state.vkDevice, 1, &panelChain.copyFences[imageIndex], VK_TRUE, UINT64_MAX));
        VKR(vkResetFences(state.vkDevice, 1, &panelChain.copyFences[imageIndex]));
    }
    if (imageIndex < panelChain.pendingImages.size() && panelChain.pendingImages[imageIndex] != nullptr) {
        AImage_delete(panelChain.pendingImages[imageIndex]);
        panelChain.pendingImages[imageIndex] = nullptr;
    }

    VkCommandBuffer cmd = (imageIndex < panelChain.copyCmds.size() && panelChain.copyCmds[imageIndex] != VK_NULL_HANDLE)
                              ? panelChain.copyCmds[imageIndex]
                              : state.uiCopyCmd;

    // 3. Gravar cópia direta GPU -> GPU sem bloqueio de CPU (R-06)
    VKR(vkResetCommandBuffer(cmd, 0));
    VkCommandBufferBeginInfo beginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VKR(vkBeginCommandBuffer(cmd, &beginInfo));

    VkImageMemoryBarrier barriers[2]{};
    barriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barriers[0].srcAccessMask = 0;
    barriers[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barriers[0].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barriers[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barriers[0].image = srcImage;
    barriers[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    barriers[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barriers[1].srcAccessMask = 0;
    barriers[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barriers[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barriers[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barriers[1].image = dstImage;
    barriers[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, barriers);

    VkImageCopy region{};
    region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.extent = {width, height, 1};
    vkCmdCopyImage(cmd, srcImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   dstImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    VkImageMemoryBarrier dstBarrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    dstBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    dstBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    dstBarrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
    dstBarrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    dstBarrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    dstBarrier.image = dstImage;
    dstBarrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        0, 0, nullptr, 0, nullptr, 1, &dstBarrier);

    VKR(vkEndCommandBuffer(cmd));

    VkFence submitFence = (imageIndex < panelChain.copyFences.size()) ? panelChain.copyFences[imageIndex] : VK_NULL_HANDLE;
    VkSubmitInfo submitInfo{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &cmd;
    VKR(vkQueueSubmit(state.vkQueue, 1, &submitInfo, submitFence));

    // Store the adopted AImage to only be deleted once the slot's fence signals (P-03).
    if (imageIndex < panelChain.pendingImages.size()) {
        panelChain.pendingImages[imageIndex] = image;
    }

    // 4. Liberar swapchain para o compositor OpenXR
    XrSwapchainImageReleaseInfo relInfo{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    OXR(xrReleaseSwapchainImage(panelChain.handle, &relInfo));
    return true;
}

// Inicializa a imagem do retículo laser uma única vez no swapchain dedicado
static void InitCursorSwapchain(AppState& state) {
    if (state.cursorSwapchain.handle == XR_NULL_HANDLE || state.uiCopyCmd == VK_NULL_HANDLE) return;

    XrSwapchainImageAcquireInfo acq{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    uint32_t imgIndex = 0;
    if (xrAcquireSwapchainImage(state.cursorSwapchain.handle, &acq, &imgIndex) != XR_SUCCESS) return;
    XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wait.timeout = XR_INFINITE_DURATION;
    if (xrWaitSwapchainImage(state.cursorSwapchain.handle, &wait) != XR_SUCCESS) return;

    constexpr uint32_t kSize = 64;
    std::vector<uint32_t> pixels(kSize * kSize, 0);
    const float center = (kSize - 1) * 0.5f;
    const float innerR = 8.0f;
    const float ringR1 = 18.0f;
    const float ringR2 = 24.0f;

    for (uint32_t y = 0; y < kSize; y++) {
        for (uint32_t x = 0; x < kSize; x++) {
            float dx = static_cast<float>(x) - center;
            float dy = static_cast<float>(y) - center;
            float dist = sqrtf(dx * dx + dy * dy);

            if (dist <= innerR) {
                float a = (dist > (innerR - 1.0f)) ? (innerR - dist) : 1.0f;
                uint8_t alpha = static_cast<uint8_t>(a * 255.0f);
                pixels[y * kSize + x] = (alpha << 24) | (0xFF << 16) | (0xD0 << 8) | 0x00;
            } else if (dist >= ringR1 && dist <= (ringR2 + 1.0f)) {
                float a = 1.0f;
                if (dist < (ringR1 + 1.0f)) a = dist - ringR1;
                else if (dist > ringR2) a = (ringR2 + 1.0f) - dist;
                float clamped = fmaxf(0.0f, fminf(1.0f, a));
                uint8_t alpha = static_cast<uint8_t>(clamped * 230.0f);
                pixels[y * kSize + x] = (alpha << 24) | (0xFF << 16) | (0xFF << 8) | 0xFF;
            }
        }
    }

    const VkDeviceSize bufSize = (VkDeviceSize)kSize * kSize * 4;
    VkBuffer stagingBuf;
    VkDeviceMemory stagingMem;

    VkBufferCreateInfo bufInfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bufInfo.size = bufSize;
    bufInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VKR(vkCreateBuffer(state.vkDevice, &bufInfo, nullptr, &stagingBuf));

    VkMemoryRequirements memReqs;
    vkGetBufferMemoryRequirements(state.vkDevice, stagingBuf, &memReqs);
    uint32_t memTypeIdx = FindMemoryType(state, memReqs.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);

    VkMemoryAllocateInfo allocInfo{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocInfo.allocationSize = memReqs.size;
    allocInfo.memoryTypeIndex = memTypeIdx;
    VKR(vkAllocateMemory(state.vkDevice, &allocInfo, nullptr, &stagingMem));
    VKR(vkBindBufferMemory(state.vkDevice, stagingBuf, stagingMem, 0));

    void* mapped = nullptr;
    VKR(vkMapMemory(state.vkDevice, stagingMem, 0, bufSize, 0, &mapped));
    memcpy(mapped, pixels.data(), (size_t)bufSize);
    vkUnmapMemory(state.vkDevice, stagingMem);

    VKR(vkResetCommandBuffer(state.uiCopyCmd, 0));
    VkCommandBufferBeginInfo beginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VKR(vkBeginCommandBuffer(state.uiCopyCmd, &beginInfo));

    VkImage cursorImg = state.cursorSwapchain.images[imgIndex].image;

    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcAccessMask = 0;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.image = cursorImg;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(state.uiCopyCmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);

    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {kSize, kSize, 1};
    vkCmdCopyBufferToImage(state.uiCopyCmd, stagingBuf, cursorImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    vkCmdPipelineBarrier(state.uiCopyCmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        0, 0, nullptr, 0, nullptr, 1, &barrier);

    VKR(vkEndCommandBuffer(state.uiCopyCmd));

    VkSubmitInfo submitInfo{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &state.uiCopyCmd;
    VKR(vkQueueSubmit(state.vkQueue, 1, &submitInfo, VK_NULL_HANDLE));
    VKR(vkQueueWaitIdle(state.vkQueue));

    vkDestroyBuffer(state.vkDevice, stagingBuf, nullptr);
    vkFreeMemory(state.vkDevice, stagingMem, nullptr);

    XrSwapchainImageReleaseInfo rel{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    OXR(xrReleaseSwapchainImage(state.cursorSwapchain.handle, &rel));
}

// Inicializa o swapchain do raio laser (beam) como textura 32x128 com decaimento suave.
// O feixe é compositado como XrCompositionLayerQuad após os painéis de UI, garantindo
// que fique visível à frente da interface sem z-fighting ou oclusão por composição (R-01).
static void InitBeamSwapchain(AppState& state) {
    if (state.beamSwapchain.handle == XR_NULL_HANDLE || state.uiCopyCmd == VK_NULL_HANDLE) return;

    XrSwapchainImageAcquireInfo acq{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    uint32_t imgIndex = 0;
    if (xrAcquireSwapchainImage(state.beamSwapchain.handle, &acq, &imgIndex) != XR_SUCCESS) return;
    XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wait.timeout = XR_INFINITE_DURATION;
    if (xrWaitSwapchainImage(state.beamSwapchain.handle, &wait) != XR_SUCCESS) return;

    constexpr uint32_t kWidth = 32;
    constexpr uint32_t kHeight = 128;
    std::vector<uint32_t> pixels(kWidth * kHeight, 0);

    const float centerX = (kWidth - 1) * 0.5f;
    for (uint32_t y = 0; y < kHeight; y++) {
        float ny = (kHeight > 1) ? (static_cast<float>(y) / (kHeight - 1)) : 0.5f;
        float yFade = 1.0f;
        if (ny < 0.05f) yFade = ny / 0.05f;
        else if (ny > 0.95f) yFade = (1.0f - ny) / 0.05f;

        for (uint32_t x = 0; x < kWidth; x++) {
            float dx = fabsf(static_cast<float>(x) - centerX) / (kWidth * 0.5f);
            if (dx < 1.0f) {
                float xFactor = cosf(dx * 1.5707963f);
                float alphaVal = xFactor * xFactor * yFade;
                uint8_t a = static_cast<uint8_t>(fminf(fmaxf(alphaVal, 0.0f), 1.0f) * 220.0f);

                // Ciano/azul elétrico correspondente à cor do retículo e do beam original
                uint8_t r = static_cast<uint8_t>(50.0f * (1.0f - dx));
                uint8_t g = static_cast<uint8_t>(200.0f + 40.0f * (1.0f - dx));
                uint8_t b = 255;

                // Formato RGBA8 na memória: (A << 24) | (B << 16) | (G << 8) | R
                pixels[y * kWidth + x] = (static_cast<uint32_t>(a) << 24) |
                                         (static_cast<uint32_t>(b) << 16) |
                                         (static_cast<uint32_t>(g) << 8) |
                                         static_cast<uint32_t>(r);
            }
        }
    }

    const VkDeviceSize bufSize = (VkDeviceSize)kWidth * kHeight * 4;
    VkBuffer stagingBuf;
    VkDeviceMemory stagingMem;

    VkBufferCreateInfo bufInfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bufInfo.size = bufSize;
    bufInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VKR(vkCreateBuffer(state.vkDevice, &bufInfo, nullptr, &stagingBuf));

    VkMemoryRequirements memReqs;
    vkGetBufferMemoryRequirements(state.vkDevice, stagingBuf, &memReqs);
    uint32_t memTypeIdx = FindMemoryType(state, memReqs.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);

    VkMemoryAllocateInfo allocInfo{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocInfo.allocationSize = memReqs.size;
    allocInfo.memoryTypeIndex = memTypeIdx;
    VKR(vkAllocateMemory(state.vkDevice, &allocInfo, nullptr, &stagingMem));
    VKR(vkBindBufferMemory(state.vkDevice, stagingBuf, stagingMem, 0));

    void* mapped = nullptr;
    VKR(vkMapMemory(state.vkDevice, stagingMem, 0, bufSize, 0, &mapped));
    memcpy(mapped, pixels.data(), (size_t)bufSize);
    vkUnmapMemory(state.vkDevice, stagingMem);

    VKR(vkResetCommandBuffer(state.uiCopyCmd, 0));
    VkCommandBufferBeginInfo beginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VKR(vkBeginCommandBuffer(state.uiCopyCmd, &beginInfo));

    VkImage beamImg = state.beamSwapchain.images[imgIndex].image;

    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcAccessMask = 0;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.image = beamImg;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(state.uiCopyCmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);

    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {kWidth, kHeight, 1};
    vkCmdCopyBufferToImage(state.uiCopyCmd, stagingBuf, beamImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    vkCmdPipelineBarrier(state.uiCopyCmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        0, 0, nullptr, 0, nullptr, 1, &barrier);

    VKR(vkEndCommandBuffer(state.uiCopyCmd));

    VkSubmitInfo submitInfo{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &state.uiCopyCmd;
    VKR(vkQueueSubmit(state.vkQueue, 1, &submitInfo, VK_NULL_HANDLE));
    VKR(vkQueueWaitIdle(state.vkQueue));

    vkDestroyBuffer(state.vkDevice, stagingBuf, nullptr);
    vkFreeMemory(state.vkDevice, stagingMem, nullptr);

    XrSwapchainImageReleaseInfo rel{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    OXR(xrReleaseSwapchainImage(state.beamSwapchain.handle, &rel));
}

// Mesma logica de UpdateUiImageFromHwb, mas a fonte e um buffer de bytes RGBA
// crus em memoria (nao um AHardwareBuffer) — usado pelo preview de arrasto
// (ver g_scrubOverlay* acima). Sem stride/lock: o buffer chega do Kotlin via
// JNI ja compacto (largura*4 bytes por linha).
static void UpdateUiImageFromBytes(AppState& state, const uint8_t* data, uint32_t width, uint32_t height, VkImage dstImage,
                                   VkDeviceSize sizeBytes = 0, uint32_t mipLevels = 1) {
    const VkDeviceSize bufSize = sizeBytes ? sizeBytes : (VkDeviceSize)width * height * 4;
    VkBuffer stagingBuf;
    VkDeviceMemory stagingMem;

    VkBufferCreateInfo bufInfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bufInfo.size  = bufSize;
    bufInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VKR(vkCreateBuffer(state.vkDevice, &bufInfo, nullptr, &stagingBuf));

    VkMemoryRequirements memReqs;
    vkGetBufferMemoryRequirements(state.vkDevice, stagingBuf, &memReqs);
    VkPhysicalDeviceMemoryProperties memProps;
    vkGetPhysicalDeviceMemoryProperties(state.vkPhysicalDevice, &memProps);
    uint32_t memTypeIdx = UINT32_MAX;
    const auto hostVisible = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
        if ((memReqs.memoryTypeBits & (1u << i)) &&
            ((memProps.memoryTypes[i].propertyFlags & hostVisible) == hostVisible)) {
            memTypeIdx = i; break;
        }
    }
    VkMemoryAllocateInfo allocInfo{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocInfo.allocationSize  = memReqs.size;
    allocInfo.memoryTypeIndex = memTypeIdx;
    VKR(vkAllocateMemory(state.vkDevice, &allocInfo, nullptr, &stagingMem));
    VKR(vkBindBufferMemory(state.vkDevice, stagingBuf, stagingMem, 0));

    void* dst = nullptr;
    VKR(vkMapMemory(state.vkDevice, stagingMem, 0, bufSize, 0, &dst));
    memcpy(dst, data, (size_t)bufSize);
    vkUnmapMemory(state.vkDevice, stagingMem);

    VkCommandBufferAllocateInfo cbAlloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbAlloc.commandPool        = state.vkCommandPool;
    cbAlloc.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbAlloc.commandBufferCount = 1;
    VkCommandBuffer cmd;
    VKR(vkAllocateCommandBuffers(state.vkDevice, &cbAlloc, &cmd));

    VkCommandBufferBeginInfo beginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VKR(vkBeginCommandBuffer(cmd, &beginInfo));

    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcAccessMask = 0;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.image = dstImage;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, mipLevels, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);

    VkBufferImageCopy region{};
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.layerCount = 1;
    region.imageExtent = {width, height, 1};
    vkCmdCopyBufferToImage(cmd, stagingBuf, dstImage,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    if (mipLevels <= 1) {
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    } else {
        for (uint32_t level = 1; level < mipLevels; ++level) {
            const int32_t prevWidth = static_cast<int32_t>(std::max(1u, width >> (level - 1)));
            const int32_t prevHeight = static_cast<int32_t>(std::max(1u, height >> (level - 1)));
            const int32_t curWidth = static_cast<int32_t>(std::max(1u, width >> level));
            const int32_t curHeight = static_cast<int32_t>(std::max(1u, height >> level));

            // 1. Pipeline barrier on level - 1: TRANSFER_DST_OPTIMAL -> TRANSFER_SRC_OPTIMAL
            barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, level - 1, 1, 0, 1};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);

            // 2. Blit from level - 1 to level
            VkImageBlit blit{};
            blit.srcOffsets[0] = {0, 0, 0};
            blit.srcOffsets[1] = {prevWidth, prevHeight, 1};
            blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            blit.srcSubresource.mipLevel = level - 1;
            blit.srcSubresource.baseArrayLayer = 0;
            blit.srcSubresource.layerCount = 1;
            blit.dstOffsets[0] = {0, 0, 0};
            blit.dstOffsets[1] = {curWidth, curHeight, 1};
            blit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            blit.dstSubresource.mipLevel = level;
            blit.dstSubresource.baseArrayLayer = 0;
            blit.dstSubresource.layerCount = 1;
            vkCmdBlitImage(cmd, dstImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           dstImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);

            // 3. Pipeline barrier on level - 1: TRANSFER_SRC_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL
            barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, level - 1, 1, 0, 1};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
        }

        // Transition the last level (mipLevels - 1, levelCount = 1) from TRANSFER_DST_OPTIMAL to SHADER_READ_ONLY_OPTIMAL
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, mipLevels - 1, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    }

    VKR(vkEndCommandBuffer(cmd));
    VkSubmitInfo submitInfo{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &cmd;
    VKR(vkQueueSubmit(state.vkQueue, 1, &submitInfo, VK_NULL_HANDLE));
    VKR(vkQueueWaitIdle(state.vkQueue));

    vkFreeCommandBuffers(state.vkDevice, state.vkCommandPool, 1, &cmd);
    vkDestroyBuffer(state.vkDevice, stagingBuf, nullptr);
    vkFreeMemory(state.vkDevice, stagingMem, nullptr);
}

// Garante que a VkImage/descriptor set do preview de arrasto existem e tem o
// tamanho pedido — recria a imagem (mas nao o pool/descriptor set, so
// reescritos) se o tamanho mudou desde a ultima chamada (rede usa sempre
// SCRUB_WIDTH/HEIGHT fixos, local pode variar com a resolucao do video).
// Precisa de state.uiSampler/uiDescriptorSetLayout ja criados (CreateUiPipeline).
static void EnsureScrubOverlayTexture(AppState& state, uint32_t width, uint32_t height) {
    if (!state.scrubOverlayReady || state.scrubOverlayTexWidth != width || state.scrubOverlayTexHeight != height) {
        if (state.scrubOverlayImageView != VK_NULL_HANDLE) {
            vkDestroyImageView(state.vkDevice, state.scrubOverlayImageView, nullptr);
            state.scrubOverlayImageView = VK_NULL_HANDLE;
        }
        if (state.scrubOverlayImage != VK_NULL_HANDLE) {
            vkDestroyImage(state.vkDevice, state.scrubOverlayImage, nullptr);
            state.scrubOverlayImage = VK_NULL_HANDLE;
        }
        if (state.scrubOverlayImageMemory != VK_NULL_HANDLE) {
            vkFreeMemory(state.vkDevice, state.scrubOverlayImageMemory, nullptr);
            state.scrubOverlayImageMemory = VK_NULL_HANDLE;
        }
        // Gamma-coded video thumbnails drawn with the raw ui.frag: an sRGB view decodes on sampling so the
        // eye swapchain's sRGB encode round-trips, matching the linearized video underneath.
        CreateUiImage(state, width, height, state.scrubOverlayImage, state.scrubOverlayImageMemory, state.scrubOverlayImageView,
                      VK_FORMAT_R8G8B8A8_SRGB);
        state.scrubOverlayTexWidth = width;
        state.scrubOverlayTexHeight = height;
        state.scrubOverlayReady = true;
    }

    if (state.scrubOverlayDescriptorPool == VK_NULL_HANDLE) {
        VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1};
        VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        poolInfo.flags         = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        poolInfo.maxSets       = 1;
        poolInfo.poolSizeCount = 1;
        poolInfo.pPoolSizes    = &poolSize;
        VKR(vkCreateDescriptorPool(state.vkDevice, &poolInfo, nullptr, &state.scrubOverlayDescriptorPool));

        VkDescriptorSetAllocateInfo dsAlloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dsAlloc.descriptorPool     = state.scrubOverlayDescriptorPool;
        dsAlloc.descriptorSetCount = 1;
        dsAlloc.pSetLayouts        = &state.uiDescriptorSetLayout;
        VKR(vkAllocateDescriptorSets(state.vkDevice, &dsAlloc, &state.scrubOverlayDescriptorSet));
    }

    VkDescriptorImageInfo imgInfo{};
    imgInfo.sampler     = state.uiSampler;
    imgInfo.imageView   = state.scrubOverlayImageView;
    imgInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet          = state.scrubOverlayDescriptorSet;
    write.dstBinding      = 0;
    write.descriptorCount = 1;
    write.descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo      = &imgInfo;
    vkUpdateDescriptorSets(state.vkDevice, 1, &write, 0, nullptr);
}

// Cria o pipeline de UI (alpha blending, sampler normal, ui.vert/ui.frag).
void CreateUiPipeline(AppState& state, android_app* app) {
    VkSamplerCreateInfo samplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    samplerInfo.magFilter = VK_FILTER_LINEAR;
    samplerInfo.minFilter = VK_FILTER_LINEAR;
    samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    // A feature so foi habilitada no device (CreateVulkanInstanceAndDevice)
    // se suportada — pedir anisotropia sem isso e uso invalido da API.
    samplerInfo.anisotropyEnable = state.supportsAnisotropy ? VK_TRUE : VK_FALSE;
    samplerInfo.maxAnisotropy = state.supportsAnisotropy ? 4.0f : 1.0f;
    VKR(vkCreateSampler(state.vkDevice, &samplerInfo, nullptr, &state.uiSampler));

    // Descriptor set layout com sampler nao imutavel (RGBA normal)
    VkDescriptorSetLayoutBinding binding{};
    binding.binding         = 0;
    binding.descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    binding.descriptorCount = 1;
    binding.stageFlags      = VK_SHADER_STAGE_FRAGMENT_BIT;
    binding.pImmutableSamplers = &state.uiSampler;

    VkDescriptorSetLayoutCreateInfo dsLayout{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dsLayout.bindingCount = 1;
    dsLayout.pBindings    = &binding;
    VKR(vkCreateDescriptorSetLayout(state.vkDevice, &dsLayout, nullptr, &state.uiDescriptorSetLayout));

    // Pool para 3 sets (ui + controls + modal)
    VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3};
    VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    poolInfo.flags         = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    poolInfo.maxSets       = 3;
    poolInfo.poolSizeCount = 1;
    poolInfo.pPoolSizes    = &poolSize;
    VKR(vkCreateDescriptorPool(state.vkDevice, &poolInfo, nullptr, &state.uiDescriptorPool));

    // Push constant: MVP (64 bytes) + alpha (4 bytes) + pad (12 bytes)
    VkPushConstantRange pcRange{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(UiPushConstants)};
    VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layoutInfo.setLayoutCount        = 1;
    layoutInfo.pSetLayouts           = &state.uiDescriptorSetLayout;
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges   = &pcRange;
    VKR(vkCreatePipelineLayout(state.vkDevice, &layoutInfo, nullptr, &state.uiPipelineLayout));

    // Shaders
    VkShaderModule vertMod, fragMod;
    VkShaderModuleCreateInfo smInfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smInfo.codeSize = sizeof(kUiVertSpirv); smInfo.pCode = reinterpret_cast<const uint32_t*>(kUiVertSpirv);
    VKR(vkCreateShaderModule(state.vkDevice, &smInfo, nullptr, &vertMod));
    smInfo.codeSize = sizeof(kUiFragSpirv); smInfo.pCode = reinterpret_cast<const uint32_t*>(kUiFragSpirv);
    VKR(vkCreateShaderModule(state.vkDevice, &smInfo, nullptr, &fragMod));

    VkPipelineShaderStageCreateInfo stages[2] = {};
    stages[0].sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage  = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertMod;
    stages[0].pName  = "main";
    stages[1].sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage  = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragMod;
    stages[1].pName  = "main";

    // Mesmo vertex layout do quad de video (posicao + UV)
    VkVertexInputBindingDescription bindingDesc{0, 5 * sizeof(float), VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription attrs[2] = {
        {0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0},
        {1, 0, VK_FORMAT_R32G32_SFLOAT, 3 * sizeof(float)},
    };
    VkPipelineVertexInputStateCreateInfo vtxInput{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vtxInput.vertexBindingDescriptionCount   = 1;
    vtxInput.pVertexBindingDescriptions      = &bindingDesc;
    vtxInput.vertexAttributeDescriptionCount = 2;
    vtxInput.pVertexAttributeDescriptions    = attrs;

    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;

    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1; vp.scissorCount = 1;
    VkDynamicState dynStates[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dyn{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dyn.dynamicStateCount = 2; dyn.pDynamicStates = dynStates;

    VkPipelineRasterizationStateCreateInfo rast{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rast.polygonMode = VK_POLYGON_MODE_FILL;
    rast.cullMode    = VK_CULL_MODE_NONE; // UI pode ser vista de qualquer angulo
    rast.frontFace   = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rast.lineWidth   = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = state.msaaSamples;

    // Alpha blending (SRC_ALPHA / ONE_MINUS_SRC_ALPHA) — mesmo do GLES (vr_player_app.cpp:863-868)
    VkPipelineColorBlendAttachmentState blendAtt{};
    blendAtt.blendEnable         = VK_TRUE;
    blendAtt.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    blendAtt.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    blendAtt.colorBlendOp        = VK_BLEND_OP_ADD;
    // ONE rather than SRC_ALPHA for the alpha channel: SRC_ALPHA squares the source alpha, so over the transparent
    // hole of the direct video layer an overlay would end up fainter than it is.
    blendAtt.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    blendAtt.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    blendAtt.alphaBlendOp        = VK_BLEND_OP_ADD;
    blendAtt.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                              VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = 1; blend.pAttachments = &blendAtt;

    VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    ds.depthTestEnable  = VK_FALSE;
    ds.depthWriteEnable = VK_FALSE;

    VkGraphicsPipelineCreateInfo pipeInfo{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pipeInfo.stageCount          = 2;
    pipeInfo.pStages             = stages;
    pipeInfo.pVertexInputState   = &vtxInput;
    pipeInfo.pInputAssemblyState = &ia;
    pipeInfo.pViewportState      = &vp;
    pipeInfo.pRasterizationState = &rast;
    pipeInfo.pMultisampleState   = &ms;
    pipeInfo.pColorBlendState    = &blend;
    pipeInfo.pDepthStencilState  = &ds;
    pipeInfo.pDynamicState       = &dyn;
    pipeInfo.layout              = state.uiPipelineLayout;
    pipeInfo.renderPass          = state.renderPass;
    VKR(vkCreateGraphicsPipelines(state.vkDevice, VK_NULL_HANDLE, 1, &pipeInfo, nullptr, &state.uiPipeline));

    vkDestroyShaderModule(state.vkDevice, vertMod, nullptr);
    vkDestroyShaderModule(state.vkDevice, fragMod, nullptr);

    // Alocar VkImages para UI, controles e modal
    CreateUiImage(state, kUiTexWidth, kUiTexHeight, state.uiImage, state.uiImageMemory, state.uiImageView);
    CreateUiImage(state, kControlsTexWidth, kControlsTexHeight, state.controlsImage, state.controlsImageMemory, state.controlsImageView);
    CreateUiImage(state, kModalTexWidth, kModalTexHeight, state.modalImage, state.modalImageMemory, state.modalImageView);

    // Alocar descriptor sets para UI, controles e modal
    VkDescriptorSetAllocateInfo dsAlloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsAlloc.descriptorPool     = state.uiDescriptorPool;
    dsAlloc.descriptorSetCount = 1;
    dsAlloc.pSetLayouts        = &state.uiDescriptorSetLayout;
    VKR(vkAllocateDescriptorSets(state.vkDevice, &dsAlloc, &state.uiDescriptorSet));
    VKR(vkAllocateDescriptorSets(state.vkDevice, &dsAlloc, &state.controlsDescriptorSet));
    VKR(vkAllocateDescriptorSets(state.vkDevice, &dsAlloc, &state.modalDescriptorSet));

    // Atualizar descriptor sets com as image views
    auto writeUiDs = [&](VkDescriptorSet ds, VkImageView view) {
        VkDescriptorImageInfo imgInfo{};
        imgInfo.sampler     = state.uiSampler;
        imgInfo.imageView   = view;
        imgInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet          = ds;
        write.dstBinding      = 0;
        write.descriptorCount = 1;
        write.descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        write.pImageInfo      = &imgInfo;
        vkUpdateDescriptorSets(state.vkDevice, 1, &write, 0, nullptr);
    };
    writeUiDs(state.uiDescriptorSet, state.uiImageView);
    writeUiDs(state.controlsDescriptorSet, state.controlsImageView);
    writeUiDs(state.modalDescriptorSet, state.modalImageView);

    // Criar AImageReaders com flags GPU_COLOR_OUTPUT para que o VirtualDisplay
    // do Kotlin possa renderizar na Surface (equivale ao GLES: vr_player_app.cpp:870-913).
    // GPU_COLOR_OUTPUT: o Kotlin escreve na Surface via VirtualDisplay/Canvas.
    // GPU_SAMPLED_IMAGE: o shader Vulkan le a textura resultante.
    // R-06: GPU_COLOR_OUTPUT para escrita do Canvas, GPU_SAMPLED_IMAGE para leitura GPU.
    // Sem CPU_READ_RARELY para permitir layout nativo de alta performance na GPU.
    media_status_t uiStatus = AImageReader_newWithUsage(
        kUiTexWidth, kUiTexHeight, AIMAGE_FORMAT_RGBA_8888,
        AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
        AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT, 2,
        &state.uiImageReader);

    media_status_t ctrlStatus = AImageReader_newWithUsage(
        kControlsTexWidth, kControlsTexHeight, AIMAGE_FORMAT_RGBA_8888,
        AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
        AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT, 2,
        &state.controlsImageReader);

    media_status_t modalStatus = AImageReader_newWithUsage(
        kModalTexWidth, kModalTexHeight, AIMAGE_FORMAT_RGBA_8888,
        AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
        AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT, 2,
        &state.modalImageReader);

    // Wiring JNI: obter ANativeWindow de cada AImageReader, converter para
    // Surface Java e chamar setupVirtualDisplay / setupControlsVirtualDisplay / setupModalVirtualDisplay.
    // Exatamente o mesmo padrao do caminho GLES (vr_player_app.cpp:878-934),
    // so que usando android_app->activity em vez de xrJava do OVRFW.
    if (app && app->activity && app->activity->vm) {
        JNIEnv* env = nullptr;
        bool attached = false;
        jint res = app->activity->vm->GetEnv((void**)&env, JNI_VERSION_1_6);
        if (res == JNI_EDETACHED) {
            app->activity->vm->AttachCurrentThread(&env, nullptr);
            attached = true;
        }

        if (env) {
            jobject activityObj = app->activity->clazz;
            jclass vrActivityClass = env->GetObjectClass(activityObj);

            // --- UI (file browser, kUiTexWidth x kUiTexHeight) ---
            if (uiStatus == AMEDIA_OK && state.uiImageReader) {
                ANativeWindow* uiWindow = nullptr;
                AImageReader_getWindow(state.uiImageReader, &uiWindow);
                if (uiWindow) {
                    jobject uiSurface = ANativeWindow_toSurface(env, uiWindow);
                    jmethodID setupUI = env->GetStaticMethodID(
                        vrActivityClass, "setupVirtualDisplay",
                        "(Lcom/tucavr/VRActivity;Landroid/view/Surface;II)V");
                    if (setupUI) {
                        env->CallStaticVoidMethod(vrActivityClass, setupUI,
                            activityObj, uiSurface, (jint)kUiTexWidth, (jint)kUiTexHeight);
                        LOGI("Estagio 4: setupVirtualDisplay (UI %ux%u) chamado com sucesso", kUiTexWidth, kUiTexHeight);
                    } else {
                        LOGE("Estagio 4: setupVirtualDisplay NAO ENCONTRADO");
                    }
                    env->DeleteLocalRef(uiSurface);
                } else {
                    LOGE("Estagio 4: AImageReader_getWindow retornou null para UI");
                }
            } else {
                LOGE("Estagio 4: AImageReader_newWithUsage falhou para UI (status=%d)", uiStatus);
            }

            // --- Controles (painel inferior, kControlsTexWidth x kControlsTexHeight) ---
            if (ctrlStatus == AMEDIA_OK && state.controlsImageReader) {
                ANativeWindow* ctrlWindow = nullptr;
                AImageReader_getWindow(state.controlsImageReader, &ctrlWindow);
                if (ctrlWindow) {
                    jobject ctrlSurface = ANativeWindow_toSurface(env, ctrlWindow);
                    jmethodID setupCtrl = env->GetStaticMethodID(
                        vrActivityClass, "setupControlsVirtualDisplay",
                        "(Lcom/tucavr/VRActivity;Landroid/view/Surface;II)V");
                    if (setupCtrl) {
                        env->CallStaticVoidMethod(vrActivityClass, setupCtrl,
                            activityObj, ctrlSurface, (jint)kControlsTexWidth, (jint)kControlsTexHeight);
                        LOGI("Estagio 4: setupControlsVirtualDisplay (%ux%u) chamado com sucesso", kControlsTexWidth, kControlsTexHeight);
                    } else {
                        LOGE("Estagio 4: setupControlsVirtualDisplay NAO ENCONTRADO");
                    }
                    env->DeleteLocalRef(ctrlSurface);
                } else {
                    LOGE("Estagio 4: AImageReader_getWindow retornou null para controles");
                }
            } else {
                LOGE("Estagio 4: AImageReader_newWithUsage falhou para controles (status=%d)", ctrlStatus);
            }

            // --- Modal (3o Quad frontal flutuante, kModalTexWidth x kModalTexHeight) ---
            if (modalStatus == AMEDIA_OK && state.modalImageReader) {
                ANativeWindow* modalWindow = nullptr;
                AImageReader_getWindow(state.modalImageReader, &modalWindow);
                if (modalWindow) {
                    jobject modalSurface = ANativeWindow_toSurface(env, modalWindow);
                    jmethodID setupModal = env->GetStaticMethodID(
                        vrActivityClass, "setupModalVirtualDisplay",
                        "(Lcom/tucavr/VRActivity;Landroid/view/Surface;II)V");
                    if (setupModal) {
                        env->CallStaticVoidMethod(vrActivityClass, setupModal,
                            activityObj, modalSurface, (jint)kModalTexWidth, (jint)kModalTexHeight);
                        LOGI("Estagio 4: setupModalVirtualDisplay (%ux%u) chamado com sucesso", kModalTexWidth, kModalTexHeight);
                    } else {
                        LOGE("Estagio 4: setupModalVirtualDisplay NAO ENCONTRADO");
                    }
                    env->DeleteLocalRef(modalSurface);
                } else {
                    LOGE("Estagio 4: AImageReader_getWindow retornou null para modal");
                }
            } else {
                LOGE("Estagio 4: AImageReader_newWithUsage falhou para modal (status=%d)", modalStatus);
            }

            env->DeleteLocalRef(vrActivityClass);
        }

        if (attached) {
            app->activity->vm->DetachCurrentThread();
        }
    } else {
        LOGE("Estagio 4: android_app nulo — VirtualDisplay nao configurado");
    }

    LOGI("Estagio 4: pipeline de UI/controles/modal criado (%ux%u + %ux%u + %ux%u)",
        kUiTexWidth, kUiTexHeight, kControlsTexWidth, kControlsTexHeight, kModalTexWidth, kModalTexHeight);
}

// Cria sob demanda (1a abertura do navegador) o AImageReader e a swapchain do painel
// e entrega a Surface ao Kotlin, que so entao cria VirtualDisplay, Gecko e Presentation.
// Roda na thread de render, entre frames, como as demais criacoes de swapchain.
// Em falha o painel e desativado e nao ha nova tentativa (browserPipelineCreated ja esta true).
void CreateBrowserPipeline(AppState& state, android_app* app) {
    auto fail = [&](const char* reason) {
        LOGE("Stage 4: browser pipeline failed: %s", reason);
        ::g_browserActive.store(false);
    };

    media_status_t browserStatus = AImageReader_newWithUsage(
        kBrowserTexWidth, kBrowserTexHeight, AIMAGE_FORMAT_RGBA_8888,
        AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
        AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT, 2,
        &state.browserImageReader);
    if (browserStatus != AMEDIA_OK || !state.browserImageReader) {
        state.browserImageReader = nullptr;
        fail("AImageReader_newWithUsage");
        return;
    }

    ANativeWindow* browserWindow = nullptr;
    AImageReader_getWindow(state.browserImageReader, &browserWindow);
    if (!browserWindow) {
        fail("AImageReader_getWindow returned null");
        return;
    }

    if (!app || !app->activity || !app->activity->vm) {
        fail("android_app is null");
        return;
    }

    CreatePanelSwapchain(state, state.browserPanelSwapchain, kBrowserTexWidth, kBrowserTexHeight);

    JNIEnv* env = nullptr;
    bool attached = false;
    if (app->activity->vm->GetEnv((void**)&env, JNI_VERSION_1_6) == JNI_EDETACHED) {
        app->activity->vm->AttachCurrentThread(&env, nullptr);
        attached = true;
    }
    if (env) {
        jobject activityObj = app->activity->clazz;
        jclass vrActivityClass = env->GetObjectClass(activityObj);
        jobject browserSurface = ANativeWindow_toSurface(env, browserWindow);
        jmethodID setupBrowser = env->GetStaticMethodID(
            vrActivityClass, "setupBrowserVirtualDisplay",
            "(Lcom/tucavr/VRActivity;Landroid/view/Surface;II)V");
        if (setupBrowser) {
            env->CallStaticVoidMethod(vrActivityClass, setupBrowser,
                activityObj, browserSurface, (jint)kBrowserTexWidth, (jint)kBrowserTexHeight);
            LOGI("Stage 4: setupBrowserVirtualDisplay (%ux%u) called successfully", kBrowserTexWidth, kBrowserTexHeight);
        } else {
            fail("setupBrowserVirtualDisplay NOT FOUND");
        }
        env->DeleteLocalRef(browserSurface);
        env->DeleteLocalRef(vrActivityClass);
    } else {
        fail("JNIEnv unavailable");
    }
    if (attached) {
        app->activity->vm->DetachCurrentThread();
    }
}

// Atualiza swapchains de UI/controles/modal a partir dos AImageReaders.
// Chamado a cada frame antes de RenderFrame.
void UpdateUiFrames(AppState& state) {
    ReleaseCompletedPanelImages(state, state.uiPanelSwapchain);
    ReleaseCompletedPanelImages(state, state.controlsPanelSwapchain);
    ReleaseCompletedPanelImages(state, state.modalPanelSwapchain);
    ReleaseCompletedPanelImages(state, state.browserPanelSwapchain);

    auto acquireAndUpdate = [&](AImageReader* reader, EyeSwapchain& panelChain, bool& hasFrame,
                                 uint32_t w, uint32_t h) {
        if (!reader) return;
        AImage* image = nullptr;
        if (AImageReader_acquireLatestImage(reader, &image) == AMEDIA_OK && image) {
            AHardwareBuffer* hwb = nullptr;
            AImage_getHardwareBuffer(image, &hwb);
            bool adopted = false;
            if (hwb) {
                adopted = UpdatePanelSwapchainFromHwb(state, panelChain, hwb, w, h, image);
                if (adopted) {
                    hasFrame = true;
                }
            }
            if (!adopted) {
                AImage_delete(image);
            }
        }
    };
    acquireAndUpdate(state.uiImageReader, state.uiPanelSwapchain, state.uiHasFrame, kUiTexWidth, kUiTexHeight);

    const bool controlsVisible = (state.controlsAlpha > 0.05f);
    if (!controlsVisible && state.controlsHasFrame) {
        // Discard any incoming frame while hidden without copying to GPU swapchain (P-02)
        if (state.controlsImageReader) {
            AImage* image = nullptr;
            if (AImageReader_acquireLatestImage(state.controlsImageReader, &image) == AMEDIA_OK && image) {
                AImage_delete(image);
            }
        }
    } else {
        acquireAndUpdate(state.controlsImageReader, state.controlsPanelSwapchain, state.controlsHasFrame,
                         kControlsTexWidth, kControlsTexHeight);
    }

    acquireAndUpdate(state.modalImageReader, state.modalPanelSwapchain, state.modalHasFrame, kModalTexWidth, kModalTexHeight);
    if (g_browserActive.load() && !state.browserPipelineCreated) {
        state.browserPipelineCreated = true;
        CreateBrowserPipeline(state, state.app);
    }
    if (g_browserActive.load()) {
        acquireAndUpdate(state.browserImageReader, state.browserPanelSwapchain, state.browserHasFrame, kBrowserTexWidth, kBrowserTexHeight);
        state.browserActive = state.browserHasFrame;
    } else {
        state.browserHasFrame = false;
        state.browserActive = false;
        state.browserPoseInitialized = false;
    }
}

// ===========================================================================
// ESTÁGIO 5 — Pipeline estereo/esfera e geometria de globo
// Porta os modos SBS/OU/Sphere360/Sphere180 do caminho GLES.
// ===========================================================================

// Gera a malha da esfera equiretangular (equivalente a OVRFW::BuildGlobe).
// Parametros: rings x slices (caminho GLES usa ~70x128, documentado em
// vr_player_app.cpp:843 "resolucao 128x~70"). UV mapeado linearmente sobre
// [0,1]x[0,1] — o fragment shader cuida do recorte polar/estereo.
void CreateSphereGeometry(AppState& state) {
    const int rings  = 70;
    const int slices = 128;
    const float radius = kSphereRadius;

    struct SphereVertex { float x, y, z, u, v; };
    std::vector<SphereVertex> verts;
    std::vector<uint32_t> indices;

    for (int r = 0; r <= rings; r++) {
        float phi = M_PI * r / rings; // 0..PI (polo norte ao sul)
        float vv  = (float)r / rings;
        for (int s = 0; s <= slices; s++) {
            // uu fica 0..1 linear (igual antes) — a costura da malha (vertice
            // duplicado s=0/s=slices, mesma posicao, uu=0 vs uu=1) continua
            // intacta, sem introduzir salto de interpolacao. So a posicao
            // (theta) leva um deslocamento de meia volta: sem ele, uu=0
            // (theta=0) cai em -Z (frente do usuario) — mas o fragment
            // shader (`if (uv.x < 0.25 || uv.x > 0.75) discard`) e o resto
            // do app assumem a convencao do `BuildGlobeDescriptor` do GLES
            // (GlGeometryDescriptor.cpp:606: `lon = (0.25+xf)*2*PI`, que
            // coloca xf=0.5 em -Z), verificada direto no SDK. Sem esse
            // deslocamento, o recorte de 180 descartava exatamente o
            // hemisferio da frente (o unico visivel) — bug reportado em
            // teste real de hardware ("180 nao aparece").
            float theta = 2.0f * M_PI * s / slices - (float)M_PI; // -PI..PI, uu=0.5 em -Z
            float uu    = (float)s / slices;
            // Posicao em X: positivo para theta > 0 (lado direito da textura, uu > 0.5, mapeando para +X / direita do usuario).
            // Nao deve ter sinal negativo, caso contrario a imagem seria espelhada horizontalmente (leitura em espelho).
            float x =  radius * sinf(phi) * sinf(theta);
            float y =  radius * cosf(phi);
            float z = -radius * sinf(phi) * cosf(theta);
            verts.push_back({x, y, z, uu, vv});
        }
    }

    for (int r = 0; r < rings; r++) {
        for (int s = 0; s < slices; s++) {
            uint32_t a = (uint32_t)((r    ) * (slices + 1) + s    );
            uint32_t b = (uint32_t)((r    ) * (slices + 1) + s + 1);
            uint32_t c = (uint32_t)((r + 1) * (slices + 1) + s    );
            uint32_t d = (uint32_t)((r + 1) * (slices + 1) + s + 1);
            indices.push_back(a); indices.push_back(b); indices.push_back(c);
            indices.push_back(b); indices.push_back(d); indices.push_back(c);
        }
    }
    state.sphereIndexCount = (uint32_t)indices.size();

    // Helper lambda para criar buffer host-visible (staging simplificado)
    auto createDeviceBuffer = [&](VkBufferUsageFlags usage, const void* data, VkDeviceSize size,
                                   VkBuffer& outBuf, VkDeviceMemory& outMem) {
        VkBufferCreateInfo bInfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bInfo.size  = size;
        bInfo.usage = usage;
        VKR(vkCreateBuffer(state.vkDevice, &bInfo, nullptr, &outBuf));

        VkMemoryRequirements mr;
        vkGetBufferMemoryRequirements(state.vkDevice, outBuf, &mr);
        VkPhysicalDeviceMemoryProperties mp;
        vkGetPhysicalDeviceMemoryProperties(state.vkPhysicalDevice, &mp);
        uint32_t mIdx = UINT32_MAX;
        const auto hv = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
            if ((mr.memoryTypeBits & (1u << i)) && ((mp.memoryTypes[i].propertyFlags & hv) == hv)) {
                mIdx = i; break;
            }
        }
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = mr.size; ai.memoryTypeIndex = mIdx;
        VKR(vkAllocateMemory(state.vkDevice, &ai, nullptr, &outMem));
        VKR(vkBindBufferMemory(state.vkDevice, outBuf, outMem, 0));
        void* dst; VKR(vkMapMemory(state.vkDevice, outMem, 0, size, 0, &dst));
        memcpy(dst, data, (size_t)size);
        vkUnmapMemory(state.vkDevice, outMem);
    };

    createDeviceBuffer(VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
        verts.data(), verts.size() * sizeof(SphereVertex),
        state.sphereVertexBuffer, state.sphereVertexMemory);
    createDeviceBuffer(VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
        indices.data(), indices.size() * sizeof(uint32_t),
        state.sphereIndexBuffer, state.sphereIndexMemory);

    LOGI("Estagio 5: esfera gerada (%d vertices, %d indices)", (int)verts.size(), (int)indices.size());
}

// Releases Vulkan resources allocated for the fisheye mesh (#253).
void DestroyFisheyeGeometry(AppState& state) {
    if (state.fisheyeIndexBuffer != VK_NULL_HANDLE) {
        vkDestroyBuffer(state.vkDevice, state.fisheyeIndexBuffer, nullptr);
        state.fisheyeIndexBuffer = VK_NULL_HANDLE;
    }
    if (state.fisheyeIndexMemory != VK_NULL_HANDLE) {
        vkFreeMemory(state.vkDevice, state.fisheyeIndexMemory, nullptr);
        state.fisheyeIndexMemory = VK_NULL_HANDLE;
    }
    if (state.fisheyeVertexBuffer != VK_NULL_HANDLE) {
        vkDestroyBuffer(state.vkDevice, state.fisheyeVertexBuffer, nullptr);
        state.fisheyeVertexBuffer = VK_NULL_HANDLE;
    }
    if (state.fisheyeVertexMemory != VK_NULL_HANDLE) {
        vkFreeMemory(state.vkDevice, state.fisheyeVertexMemory, nullptr);
        state.fisheyeVertexMemory = VK_NULL_HANDLE;
    }
    state.fisheyeIndexCount = 0;
    state.fisheyeMeshFov = 0;
}

// Generates and uploads the fisheye hemisphere mesh with equidistant UVs (#253).
void EnsureFisheyeGeometry(AppState& state, int fovDegrees) {
    if (state.fisheyeVertexBuffer != VK_NULL_HANDLE && state.fisheyeMeshFov == fovDegrees) {
        return;
    }
    if (state.fisheyeVertexBuffer != VK_NULL_HANDLE && state.vkDevice != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(state.vkDevice);
    }
    DestroyFisheyeGeometry(state);

    constexpr int kFisheyeRings = 64;
    constexpr int kFisheyeSectors = 128;

    std::vector<FisheyeVertex> verts;
    std::vector<uint32_t> indices;
    GenerateFisheyeHemisphereMesh(static_cast<float>(fovDegrees), kFisheyeRings, kFisheyeSectors, verts, indices);

    state.fisheyeIndexCount = static_cast<uint32_t>(indices.size());
    state.fisheyeMeshFov = fovDegrees;

    auto createDeviceBuffer = [&](VkBufferUsageFlags usage, const void* data, VkDeviceSize size,
                                  VkBuffer& outBuf, VkDeviceMemory& outMem) {
        VkBufferCreateInfo bInfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bInfo.size  = size;
        bInfo.usage = usage;
        VKR(vkCreateBuffer(state.vkDevice, &bInfo, nullptr, &outBuf));

        VkMemoryRequirements mr;
        vkGetBufferMemoryRequirements(state.vkDevice, outBuf, &mr);
        VkPhysicalDeviceMemoryProperties mp;
        vkGetPhysicalDeviceMemoryProperties(state.vkPhysicalDevice, &mp);
        uint32_t mIdx = UINT32_MAX;
        const auto hv = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
            if ((mr.memoryTypeBits & (1u << i)) && ((mp.memoryTypes[i].propertyFlags & hv) == hv)) {
                mIdx = i; break;
            }
        }
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = mr.size; ai.memoryTypeIndex = mIdx;
        VKR(vkAllocateMemory(state.vkDevice, &ai, nullptr, &outMem));
        VKR(vkBindBufferMemory(state.vkDevice, outBuf, outMem, 0));
        void* dst; VKR(vkMapMemory(state.vkDevice, outMem, 0, size, 0, &dst));
        memcpy(dst, data, (size_t)size);
        vkUnmapMemory(state.vkDevice, outMem);
    };

    createDeviceBuffer(VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
        verts.data(), verts.size() * sizeof(FisheyeVertex),
        state.fisheyeVertexBuffer, state.fisheyeVertexMemory);
    createDeviceBuffer(VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
        indices.data(), indices.size() * sizeof(uint32_t),
        state.fisheyeIndexBuffer, state.fisheyeIndexMemory);

    LOGI("Fisheye: mesh generated (fov=%d, %d vertices, %d indices)",
        fovDegrees, (int)verts.size(), (int)indices.size());
}

// Cria o pipeline estereo (stereo.vert/frag) que serve SBS/OU/Sphere360/Sphere180.
// Reusa o videoDescriptorSetLayout (mesmo sampler YCbCr imutavel do Estagio 3)
// pois a textura de fonte e identica ao Estagio 3 — so a logica de UV muda.
void CreateStereoPipeline(AppState& state) {
    // Push constant: MVP (64) + 4 ints (16) = 80 bytes
    VkPushConstantRange pcRange{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(StereoPushConstants)};
    VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layoutInfo.setLayoutCount         = 1;
    layoutInfo.pSetLayouts            = &state.videoDescriptorSetLayout; // reusa YCbCr layout
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges    = &pcRange;
    VKR(vkCreatePipelineLayout(state.vkDevice, &layoutInfo, nullptr, &state.stereoPipelineLayout));

    VkShaderModule vertMod, fragMod;
    VkShaderModuleCreateInfo smInfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smInfo.codeSize = sizeof(kStereoVertSpirv); smInfo.pCode = reinterpret_cast<const uint32_t*>(kStereoVertSpirv);
    VKR(vkCreateShaderModule(state.vkDevice, &smInfo, nullptr, &vertMod));
    smInfo.codeSize = sizeof(kStereoFragSpirv); smInfo.pCode = reinterpret_cast<const uint32_t*>(kStereoFragSpirv);
    VKR(vkCreateShaderModule(state.vkDevice, &smInfo, nullptr, &fragMod));

    VkPipelineShaderStageCreateInfo stages[2] = {};
    stages[0].sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage  = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertMod; stages[0].pName = "main";
    stages[1].sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage  = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragMod; stages[1].pName = "main";

    // Vertex layout: posicao(3) + UV(2) = 5 floats
    VkVertexInputBindingDescription bindDesc{0, 5 * sizeof(float), VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription attrs[2] = {
        {0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0},
        {1, 0, VK_FORMAT_R32G32_SFLOAT, 3 * sizeof(float)},
    };
    VkPipelineVertexInputStateCreateInfo vtxInput{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vtxInput.vertexBindingDescriptionCount   = 1;
    vtxInput.pVertexBindingDescriptions      = &bindDesc;
    vtxInput.vertexAttributeDescriptionCount = 2;
    vtxInput.pVertexAttributeDescriptions    = attrs;

    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    // Triangles para a esfera (index draw); quad plano pode usar STRIP mas
    // a mesma topologia TRIANGLE_LIST funciona com ambos.
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1; vp.scissorCount = 1;
    VkDynamicState dynStates[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dyn{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dyn.dynamicStateCount = 2; dyn.pDynamicStates = dynStates;

    VkPipelineRasterizationStateCreateInfo rast{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rast.polygonMode = VK_POLYGON_MODE_FILL;
    rast.cullMode    = VK_CULL_MODE_NONE; // esfera: camera dentro (sem backface culling)
    rast.frontFace   = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rast.lineWidth   = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = state.msaaSamples;

    VkPipelineColorBlendAttachmentState blendAtt{};
    blendAtt.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = 1; blend.pAttachments = &blendAtt;

    // Sem depth test (esfera "infinitamente longe" — equivalente a
    // m_sphereSurfaceDef.graphicsCommand.GpuState.depthEnable = false no GLES)
    VkPipelineDepthStencilStateCreateInfo dsState{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    dsState.depthTestEnable  = VK_FALSE;
    dsState.depthWriteEnable = VK_FALSE;

    VkGraphicsPipelineCreateInfo pipeInfo{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pipeInfo.stageCount          = 2;
    pipeInfo.pStages             = stages;
    pipeInfo.pVertexInputState   = &vtxInput;
    pipeInfo.pInputAssemblyState = &ia;
    pipeInfo.pViewportState      = &vp;
    pipeInfo.pRasterizationState = &rast;
    pipeInfo.pMultisampleState   = &ms;
    pipeInfo.pColorBlendState    = &blend;
    pipeInfo.pDepthStencilState  = &dsState;
    pipeInfo.pDynamicState       = &dyn;
    pipeInfo.layout              = state.stereoPipelineLayout;
    pipeInfo.renderPass          = state.renderPass;
    VKR(vkCreateGraphicsPipelines(state.vkDevice, VK_NULL_HANDLE, 1, &pipeInfo, nullptr, &state.stereoPipeline));

    VkPipelineDepthStencilStateCreateInfo dsStateFlat{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    dsStateFlat.depthTestEnable  = VK_TRUE;
    dsStateFlat.depthWriteEnable = VK_TRUE;
    dsStateFlat.depthCompareOp   = VK_COMPARE_OP_LESS_OR_EQUAL;

    // Segundo pipeline, so a topologia e depth mudam: o quad SBS/OU plano (RenderFrame,
    // ramo `else` de `sphereMode`) desenha `state.videoVertexBuffer` — 4
    // vertices ordenados pra TRIANGLE_STRIP (BL,BR,TL,TR, ver
    // CreateVideoVertexBuffer) via `vkCmdDraw(cmd, 4, ...)`, sem indices.
    // Usar TRIANGLE_LIST (o `ia` acima, pensado pro index draw da esfera)
    // com esse mesmo buffer so forma 1 triangulo (vertices 0,1,2) e descarta
    // o 4o vertice — a tela aparecia cortada na diagonal, exatamente num
    // triangulo (bug reportado em teste real de hardware pros modos
    // SBS/OU planos). Mesmos shaders/layout, so a input assembly muda.
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    pipeInfo.pDepthStencilState = &dsStateFlat;
    VKR(vkCreateGraphicsPipelines(state.vkDevice, VK_NULL_HANDLE, 1, &pipeInfo, nullptr, &state.stereoFlatPipeline));

    // Terceiro pipeline: Cubemap / EAC na esfera (stereo_cubemap.vert/frag)
    // Usa topologia TRIANGLE_LIST (index draw da esfera) e o mesmo stereoPipelineLayout.
    VkShaderModule cubeVertMod, cubeFragMod;
    smInfo.codeSize = sizeof(kStereoCubemapVertSpirv); smInfo.pCode = reinterpret_cast<const uint32_t*>(kStereoCubemapVertSpirv);
    VKR(vkCreateShaderModule(state.vkDevice, &smInfo, nullptr, &cubeVertMod));
    smInfo.codeSize = sizeof(kStereoCubemapFragSpirv); smInfo.pCode = reinterpret_cast<const uint32_t*>(kStereoCubemapFragSpirv);
    VKR(vkCreateShaderModule(state.vkDevice, &smInfo, nullptr, &cubeFragMod));

    VkPipelineShaderStageCreateInfo cubeStages[2] = {};
    cubeStages[0].sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cubeStages[0].stage  = VK_SHADER_STAGE_VERTEX_BIT;
    cubeStages[0].module = cubeVertMod; cubeStages[0].pName = "main";
    cubeStages[1].sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cubeStages[1].stage  = VK_SHADER_STAGE_FRAGMENT_BIT;
    cubeStages[1].module = cubeFragMod; cubeStages[1].pName = "main";

    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    pipeInfo.pStages = cubeStages;
    pipeInfo.pDepthStencilState = &dsState;
    VKR(vkCreateGraphicsPipelines(state.vkDevice, VK_NULL_HANDLE, 1, &pipeInfo, nullptr, &state.stereoCubemapPipeline));

    vkDestroyShaderModule(state.vkDevice, cubeVertMod, nullptr);
    vkDestroyShaderModule(state.vkDevice, cubeFragMod, nullptr);

    vkDestroyShaderModule(state.vkDevice, vertMod, nullptr);
    vkDestroyShaderModule(state.vkDevice, fragMod, nullptr);
    LOGI("Estagio 5: pipeline estereo/esfera e cubemap/EAC criados");
}

static void DestroyStereoPipelines(AppState& state) {
    if (state.stereoCubemapPipeline != VK_NULL_HANDLE) {
        vkDestroyPipeline(state.vkDevice, state.stereoCubemapPipeline, nullptr);
        state.stereoCubemapPipeline = VK_NULL_HANDLE;
    }
    if (state.stereoFlatPipeline != VK_NULL_HANDLE) {
        vkDestroyPipeline(state.vkDevice, state.stereoFlatPipeline, nullptr);
        state.stereoFlatPipeline = VK_NULL_HANDLE;
    }
    if (state.stereoPipeline != VK_NULL_HANDLE) {
        vkDestroyPipeline(state.vkDevice, state.stereoPipeline, nullptr);
        state.stereoPipeline = VK_NULL_HANDLE;
    }
    if (state.stereoPipelineLayout != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(state.vkDevice, state.stereoPipelineLayout, nullptr);
        state.stereoPipelineLayout = VK_NULL_HANDLE;
    }
}

// Fase 0.3 Seção 8: Fotos 360° e Fotos 3D estéreo (T8.3, T8.4)
static void DestroyPhotoTexture(AppState& state) {
    if (state.photoImageView != VK_NULL_HANDLE) {
        vkDestroyImageView(state.vkDevice, state.photoImageView, nullptr);
        state.photoImageView = VK_NULL_HANDLE;
    }
    if (state.photoImage != VK_NULL_HANDLE) {
        vkDestroyImage(state.vkDevice, state.photoImage, nullptr);
        state.photoImage = VK_NULL_HANDLE;
    }
    if (state.photoImageMemory != VK_NULL_HANDLE) {
        vkFreeMemory(state.vkDevice, state.photoImageMemory, nullptr);
        state.photoImageMemory = VK_NULL_HANDLE;
    }
    state.photoTexWidth = 0;
    state.photoTexHeight = 0;
    state.photoMipLevels = 1;
    state.photoWidth = 0;
    state.photoHeight = 0;
    state.photoTextureReady = false;
}

static bool FormatSupportsLinearBlitMipmaps(AppState& state, VkFormat format);

// Returns false, leaving no photo texture, when the photo is larger than the device can create.
static bool EnsurePhotoTexture(AppState& state, uint32_t width, uint32_t height) {
    if (!state.photoTextureReady || state.photoTexWidth != width || state.photoTexHeight != height) {
        DestroyPhotoTexture(state);
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(state.vkPhysicalDevice, &props);
        if (width > props.limits.maxImageDimension2D || height > props.limits.maxImageDimension2D) {
            LOGW("Photo: %ux%u exceeds maxImageDimension2D %u", width, height, props.limits.maxImageDimension2D);
            return false;
        }
        // The photo pipelines' stereo.frag samples this through the mips in linear light (kMipmappedSrgbSource).
        state.photoMipLevels = FormatSupportsLinearBlitMipmaps(state, VK_FORMAT_R8G8B8A8_SRGB)
                                   ? ComputeEnvironmentTextureMipLevels(width, height, false)
                                   : 1;
        CreateUiImage(state, width, height, state.photoImage, state.photoImageMemory, state.photoImageView,
                      VK_FORMAT_R8G8B8A8_SRGB, state.photoMipLevels);
        state.photoTexWidth = width;
        state.photoTexHeight = height;
        state.photoWidth = width;
        state.photoHeight = height;
        state.photoTextureReady = true;

        VkDescriptorImageInfo imgInfo{};
        imgInfo.sampler     = state.photoSampler;
        imgInfo.imageView   = state.photoImageView;
        imgInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        VkDescriptorImageInfo lutDsInfo{};
        lutDsInfo.sampler   = state.lutSampler;
        lutDsInfo.imageView = state.lutImageView;
        lutDsInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        VkWriteDescriptorSet writes[2]{};
        writes[0].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[0].dstSet          = state.photoDescriptorSet;
        writes[0].dstBinding      = 0;
        writes[0].descriptorCount = 1;
        writes[0].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[0].pImageInfo      = &imgInfo;

        writes[1].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[1].dstSet          = state.photoDescriptorSet;
        writes[1].dstBinding      = 1;
        writes[1].descriptorCount = 1;
        writes[1].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[1].pImageInfo      = &lutDsInfo;
        vkUpdateDescriptorSets(state.vkDevice, 2, writes, 0, nullptr);
    }
    return true;
}

static void CreatePhotoPipeline(AppState& state) {
    // Trilinear through the photo's mips, unlike uiSampler (maxLod 0), so a minified photo does not alias.
    VkSamplerCreateInfo samplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    samplerInfo.magFilter = VK_FILTER_LINEAR;
    samplerInfo.minFilter = VK_FILTER_LINEAR;
    samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.anisotropyEnable = state.supportsAnisotropy ? VK_TRUE : VK_FALSE;
    samplerInfo.maxAnisotropy = state.supportsAnisotropy ? 4.0f : 1.0f;
    samplerInfo.maxLod = VK_LOD_CLAMP_NONE;
    VKR(vkCreateSampler(state.vkDevice, &samplerInfo, nullptr, &state.photoSampler));

    // Descriptor set layout: immutable photoSampler (RGBA) and the 3D LUT sampler
    VkDescriptorSetLayoutBinding bindings[2]{};
    bindings[0].binding         = 0;
    bindings[0].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[0].descriptorCount = 1;
    bindings[0].stageFlags      = VK_SHADER_STAGE_FRAGMENT_BIT;
    bindings[0].pImmutableSamplers = &state.photoSampler;

    bindings[1].binding         = 1;
    bindings[1].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[1].descriptorCount = 1;
    bindings[1].stageFlags      = VK_SHADER_STAGE_FRAGMENT_BIT;
    bindings[1].pImmutableSamplers = nullptr;

    VkDescriptorSetLayoutCreateInfo dsLayout{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dsLayout.bindingCount = 2;
    dsLayout.pBindings    = bindings;
    VKR(vkCreateDescriptorSetLayout(state.vkDevice, &dsLayout, nullptr, &state.photoDescriptorSetLayout));

    // Descriptor Pool para foto (2 sets * 2 descriptors cada)
    VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4};
    VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    poolInfo.flags         = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    poolInfo.maxSets       = 2;
    poolInfo.poolSizeCount = 1;
    poolInfo.pPoolSizes    = &poolSize;
    VKR(vkCreateDescriptorPool(state.vkDevice, &poolInfo, nullptr, &state.photoDescriptorPool));

    // Alocar descriptor set da foto
    VkDescriptorSetAllocateInfo dsAlloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsAlloc.descriptorPool     = state.photoDescriptorPool;
    dsAlloc.descriptorSetCount = 1;
    dsAlloc.pSetLayouts        = &state.photoDescriptorSetLayout;
    VKR(vkAllocateDescriptorSets(state.vkDevice, &dsAlloc, &state.photoDescriptorSet));

    if (state.lutImageView != VK_NULL_HANDLE && state.lutSampler != VK_NULL_HANDLE) {
        VkDescriptorImageInfo lutDsInfo{};
        lutDsInfo.sampler   = state.lutSampler;
        lutDsInfo.imageView = state.lutImageView;
        lutDsInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet          = state.photoDescriptorSet;
        write.dstBinding      = 1;
        write.descriptorCount = 1;
        write.descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        write.pImageInfo      = &lutDsInfo;
        vkUpdateDescriptorSets(state.vkDevice, 1, &write, 0, nullptr);
    }

    // Pipeline Layout (mesma StereoPushConstants dos shaders stereo)
    VkPushConstantRange pcRange{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(StereoPushConstants)};
    VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layoutInfo.setLayoutCount         = 1;
    layoutInfo.pSetLayouts            = &state.photoDescriptorSetLayout;
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges    = &pcRange;
    VKR(vkCreatePipelineLayout(state.vkDevice, &layoutInfo, nullptr, &state.photoPipelineLayout));

    VkShaderModule vertMod, fragMod;
    VkShaderModuleCreateInfo smInfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smInfo.codeSize = sizeof(kStereoVertSpirv); smInfo.pCode = reinterpret_cast<const uint32_t*>(kStereoVertSpirv);
    VKR(vkCreateShaderModule(state.vkDevice, &smInfo, nullptr, &vertMod));
    smInfo.codeSize = sizeof(kStereoFragSpirv); smInfo.pCode = reinterpret_cast<const uint32_t*>(kStereoFragSpirv);
    VKR(vkCreateShaderModule(state.vkDevice, &smInfo, nullptr, &fragMod));

    VkPipelineShaderStageCreateInfo stages[2] = {};
    stages[0].sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage  = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertMod; stages[0].pName = "main";
    stages[1].sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage  = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragMod; stages[1].pName = "main";
    // stereo.frag kMipmappedSrgbSource (constant_id 0); the video pipelines keep the default.
    const VkBool32 mipmappedSrgbSource = VK_TRUE;
    const VkSpecializationMapEntry specEntry{0, 0, sizeof(VkBool32)};
    VkSpecializationInfo specInfo{};
    specInfo.mapEntryCount = 1;
    specInfo.pMapEntries = &specEntry;
    specInfo.dataSize = sizeof(mipmappedSrgbSource);
    specInfo.pData = &mipmappedSrgbSource;
    stages[1].pSpecializationInfo = &specInfo;

    VkVertexInputBindingDescription bindDesc{0, 5 * sizeof(float), VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription attrs[2] = {
        {0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0},
        {1, 0, VK_FORMAT_R32G32_SFLOAT, 3 * sizeof(float)},
    };
    VkPipelineVertexInputStateCreateInfo vtxInput{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vtxInput.vertexBindingDescriptionCount   = 1;
    vtxInput.pVertexBindingDescriptions      = &bindDesc;
    vtxInput.vertexAttributeDescriptionCount = 2;
    vtxInput.pVertexAttributeDescriptions    = attrs;

    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1; vp.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo rast{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rast.polygonMode = VK_POLYGON_MODE_FILL;
    rast.cullMode    = VK_CULL_MODE_FRONT_BIT; // Esfera vista de dentro
    rast.frontFace   = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rast.lineWidth   = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = state.msaaSamples;

    VkPipelineColorBlendAttachmentState attState{};
    attState.blendEnable         = VK_FALSE;
    attState.colorWriteMask      = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                   VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = 1; blend.pAttachments = &attState;

    VkDynamicState dynStates[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dyn{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dyn.dynamicStateCount = 2; dyn.pDynamicStates = dynStates;

    VkPipelineDepthStencilStateCreateInfo dsState{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    dsState.depthTestEnable  = VK_FALSE;
    dsState.depthWriteEnable = VK_FALSE;

    VkGraphicsPipelineCreateInfo pipeInfo{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pipeInfo.stageCount          = 2;
    pipeInfo.pStages             = stages;
    pipeInfo.pVertexInputState   = &vtxInput;
    pipeInfo.pInputAssemblyState = &ia;
    pipeInfo.pViewportState      = &vp;
    pipeInfo.pRasterizationState = &rast;
    pipeInfo.pMultisampleState   = &ms;
    pipeInfo.pColorBlendState    = &blend;
    pipeInfo.pDepthStencilState  = &dsState;
    pipeInfo.pDynamicState       = &dyn;
    pipeInfo.layout              = state.photoPipelineLayout;
    pipeInfo.renderPass          = state.renderPass;

    VkPipelineDepthStencilStateCreateInfo dsStateFlat{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    dsStateFlat.depthTestEnable  = VK_TRUE;
    dsStateFlat.depthWriteEnable = VK_TRUE;
    dsStateFlat.depthCompareOp   = VK_COMPARE_OP_LESS_OR_EQUAL;

    // 1. Pipeline de foto para esfera 360/180
    pipeInfo.pDepthStencilState = &dsState;
    VKR(vkCreateGraphicsPipelines(state.vkDevice, VK_NULL_HANDLE, 1, &pipeInfo, nullptr, &state.photoStereoPipeline));

    // 2. Pipeline de foto para quad plano (TRIANGLE_STRIP, cull none para Flat/SBS/OU)
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    rast.cullMode = VK_CULL_MODE_NONE;
    pipeInfo.pDepthStencilState = &dsStateFlat;
    VKR(vkCreateGraphicsPipelines(state.vkDevice, VK_NULL_HANDLE, 1, &pipeInfo, nullptr, &state.photoStereoFlatPipeline));

    vkDestroyShaderModule(state.vkDevice, vertMod, nullptr);
    vkDestroyShaderModule(state.vkDevice, fragMod, nullptr);
    LOGI("CreatePhotoPipeline: pipelines de foto estatica criados com sucesso");
}

// Cria um vertex buffer simples para o beam (2 vertices: inicio + fim).
// O BeamRenderer original do OVRFW e muito dependente de GLES; esta versao
// usa o pipeline do quad (quad.vert/frag) com primitiva LINES para um laser
// simples, suficiente para apontar para paineis de UI.
void CreateBeamResources(AppState& state) {
    // 2 vertices: [x, y, z, u, v] para o inicio e fim do raio
    float beamVerts[10] = {
        0.0f, 0.0f, 0.0f,  0.0f, 0.0f, // inicio
        0.0f, 0.0f,-1.0f,  1.0f, 1.0f, // fim (sera atualizado por frame)
    };
    VkBufferCreateInfo bufInfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bufInfo.size  = sizeof(beamVerts);
    bufInfo.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    VKR(vkCreateBuffer(state.vkDevice, &bufInfo, nullptr, &state.beamVertexBuffer));

    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(state.vkDevice, state.beamVertexBuffer, &mr);
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(state.vkPhysicalDevice, &mp);
    uint32_t mIdx = UINT32_MAX;
    const auto hv = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if ((mr.memoryTypeBits & (1u << i)) && ((mp.memoryTypes[i].propertyFlags & hv) == hv)) {
            mIdx = i; break;
        }
    }
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = mr.size; ai.memoryTypeIndex = mIdx;
    VKR(vkAllocateMemory(state.vkDevice, &ai, nullptr, &state.beamVertexMemory));
    VKR(vkBindBufferMemory(state.vkDevice, state.beamVertexBuffer, state.beamVertexMemory, 0));
    void* dst; VKR(vkMapMemory(state.vkDevice, state.beamVertexMemory, 0, sizeof(beamVerts), 0, &dst));
    memcpy(dst, beamVerts, sizeof(beamVerts));
    vkUnmapMemory(state.vkDevice, state.beamVertexMemory);

    // Pipeline de linhas — reusa o pipeline layout do quad (push constant + cor)
    // O pipeline layout do quad ja existe (state.pipelineLayout). Criamos um
    // pipeline separado com VK_PRIMITIVE_TOPOLOGY_LINE_LIST.
    VkShaderModule vertMod, fragMod;
    VkShaderModuleCreateInfo smInfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smInfo.codeSize = sizeof(kQuadVertSpirv); smInfo.pCode = reinterpret_cast<const uint32_t*>(kQuadVertSpirv);
    VKR(vkCreateShaderModule(state.vkDevice, &smInfo, nullptr, &vertMod));
    smInfo.codeSize = sizeof(kQuadFragSpirv); smInfo.pCode = reinterpret_cast<const uint32_t*>(kQuadFragSpirv);
    VKR(vkCreateShaderModule(state.vkDevice, &smInfo, nullptr, &fragMod));

    state.beamPipelineLayout = state.pipelineLayout; // reusa sem criar novo

    VkPipelineShaderStageCreateInfo stages[2] = {};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT; stages[0].module = vertMod; stages[0].pName = "main";
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; stages[1].module = fragMod; stages[1].pName = "main";

    VkVertexInputBindingDescription bindDesc{0, 5 * sizeof(float), VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription attr{0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0};
    VkPipelineVertexInputStateCreateInfo vtxInput{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vtxInput.vertexBindingDescriptionCount = 1; vtxInput.pVertexBindingDescriptions = &bindDesc;
    vtxInput.vertexAttributeDescriptionCount = 1; vtxInput.pVertexAttributeDescriptions = &attr;

    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST;

    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1; vp.scissorCount = 1;
    VkDynamicState dynStates[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dyn{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dyn.dynamicStateCount = 2; dyn.pDynamicStates = dynStates;

    VkPipelineRasterizationStateCreateInfo rast{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rast.polygonMode = VK_POLYGON_MODE_FILL; rast.cullMode = VK_CULL_MODE_NONE;
    // lineWidth != 1.0 requer a feature wideLines, nao habilitada (nem
    // garantida no Adreno do Quest 3) — pedi-la sem checar e uso invalido
    // da API. Linha fica fina; espessura visual maior exigiria geometria de
    // quad em vez de VK_PRIMITIVE_TOPOLOGY_LINE_LIST.
    rast.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE; rast.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = state.msaaSamples;

    VkPipelineColorBlendAttachmentState blendAtt{};
    blendAtt.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = 1; blend.pAttachments = &blendAtt;

    VkPipelineDepthStencilStateCreateInfo dsState{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    dsState.depthTestEnable = VK_FALSE; dsState.depthWriteEnable = VK_FALSE;

    VkGraphicsPipelineCreateInfo pipeInfo{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pipeInfo.stageCount = 2; pipeInfo.pStages = stages;
    pipeInfo.pVertexInputState = &vtxInput; pipeInfo.pInputAssemblyState = &ia;
    pipeInfo.pViewportState = &vp; pipeInfo.pRasterizationState = &rast;
    pipeInfo.pMultisampleState = &ms; pipeInfo.pColorBlendState = &blend;
    pipeInfo.pDepthStencilState = &dsState; pipeInfo.pDynamicState = &dyn;
    pipeInfo.layout = state.beamPipelineLayout; pipeInfo.renderPass = state.renderPass;
    VKR(vkCreateGraphicsPipelines(state.vkDevice, VK_NULL_HANDLE, 1, &pipeInfo, nullptr, &state.beamPipeline));

    vkDestroyShaderModule(state.vkDevice, vertMod, nullptr);
    vkDestroyShaderModule(state.vkDevice, fragMod, nullptr);
    LOGI("Estagio 5: beam pipeline criado");
}

// Reusa quad.vert/quad.frag (MVP + cor solida no push constant), mas com
// pipeline proprio: o do quad e TRIANGLE_STRIP e sem blend, e aqui precisa de
// TRIANGLE_LIST e alpha blending pro fade.
void CreateFeedbackResources(AppState& state) {
    std::vector<float> vertices;
    for (uint32_t kind = 1; kind < vrplayer::kFeedbackKindCount; kind++) {
        vrplayer::FeedbackShape shape =
            vrplayer::GetFeedbackShape(static_cast<vrplayer::FeedbackKind>(kind));
        state.feedbackFirstVertex[kind] = static_cast<uint32_t>(vertices.size() / 3);
        state.feedbackVertexCount[kind] = shape.vertexCount;
        for (uint32_t v = 0; v < shape.vertexCount; v++) {
            vertices.push_back(shape.xy[v * 2]);
            vertices.push_back(shape.xy[v * 2 + 1]);
            vertices.push_back(0.0f);
        }
    }

    const VkDeviceSize bufferSize = vertices.size() * sizeof(float);
    VkBufferCreateInfo bufInfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bufInfo.size = bufferSize;
    bufInfo.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    bufInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VKR(vkCreateBuffer(state.vkDevice, &bufInfo, nullptr, &state.feedbackVertexBuffer));

    VkMemoryRequirements memReq{};
    vkGetBufferMemoryRequirements(state.vkDevice, state.feedbackVertexBuffer, &memReq);
    VkMemoryAllocateInfo allocInfo{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocInfo.allocationSize = memReq.size;
    allocInfo.memoryTypeIndex = FindMemoryType(
        state, memReq.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VKR(vkAllocateMemory(state.vkDevice, &allocInfo, nullptr, &state.feedbackVertexMemory));
    VKR(vkBindBufferMemory(state.vkDevice, state.feedbackVertexBuffer, state.feedbackVertexMemory, 0));

    void* mapped = nullptr;
    VKR(vkMapMemory(state.vkDevice, state.feedbackVertexMemory, 0, bufferSize, 0, &mapped));
    std::memcpy(mapped, vertices.data(), static_cast<size_t>(bufferSize));
    vkUnmapMemory(state.vkDevice, state.feedbackVertexMemory);

    VkShaderModule vertMod = CreateShaderModule(state, kQuadVertSpirv, kQuadVertSpirv_size);
    VkShaderModule fragMod = CreateShaderModule(state, kQuadFragSpirv, kQuadFragSpirv_size);

    VkPipelineShaderStageCreateInfo stages[2] = {};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT; stages[0].module = vertMod; stages[0].pName = "main";
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; stages[1].module = fragMod; stages[1].pName = "main";

    VkVertexInputBindingDescription bindDesc{0, 3 * sizeof(float), VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription attr{0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0};
    VkPipelineVertexInputStateCreateInfo vtxInput{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vtxInput.vertexBindingDescriptionCount = 1; vtxInput.pVertexBindingDescriptions = &bindDesc;
    vtxInput.vertexAttributeDescriptionCount = 1; vtxInput.pVertexAttributeDescriptions = &attr;

    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1; vp.scissorCount = 1;
    VkDynamicState dynStates[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dyn{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dyn.dynamicStateCount = 2; dyn.pDynamicStates = dynStates;

    VkPipelineRasterizationStateCreateInfo rast{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rast.polygonMode = VK_POLYGON_MODE_FILL; rast.cullMode = VK_CULL_MODE_NONE;
    rast.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE; rast.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = state.msaaSamples;

    VkPipelineColorBlendAttachmentState blendAtt{};
    blendAtt.blendEnable = VK_TRUE;
    blendAtt.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    blendAtt.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    blendAtt.colorBlendOp = VK_BLEND_OP_ADD;
    blendAtt.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    blendAtt.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    blendAtt.alphaBlendOp = VK_BLEND_OP_ADD;
    blendAtt.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = 1; blend.pAttachments = &blendAtt;

    VkPipelineDepthStencilStateCreateInfo dsState{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    dsState.depthTestEnable = VK_FALSE; dsState.depthWriteEnable = VK_FALSE;

    VkGraphicsPipelineCreateInfo pipeInfo{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pipeInfo.stageCount = 2; pipeInfo.pStages = stages;
    pipeInfo.pVertexInputState = &vtxInput; pipeInfo.pInputAssemblyState = &ia;
    pipeInfo.pViewportState = &vp; pipeInfo.pRasterizationState = &rast;
    pipeInfo.pMultisampleState = &ms; pipeInfo.pColorBlendState = &blend;
    pipeInfo.pDepthStencilState = &dsState; pipeInfo.pDynamicState = &dyn;
    pipeInfo.layout = state.pipelineLayout; pipeInfo.renderPass = state.renderPass;
    VKR(vkCreateGraphicsPipelines(state.vkDevice, VK_NULL_HANDLE, 1, &pipeInfo, nullptr, &state.feedbackPipeline));

    vkDestroyShaderModule(state.vkDevice, vertMod, nullptr);
    vkDestroyShaderModule(state.vkDevice, fragMod, nullptr);
    LOGI("Overlay de feedback: pipeline criado (%zu vertices)", vertices.size() / 3);
}

// ============================================================================
// Subtitles: PGS bitmaps + Android Canvas rasterized text/ASS textures
// ============================================================================

static void EnsurePgsSubtitleTexture(AppState& state, uint32_t width, uint32_t height) {
    if (!state.pgsSubtitleReady || state.pgsSubtitleTexWidth != width || state.pgsSubtitleTexHeight != height) {
        if (state.pgsSubtitleImageView != VK_NULL_HANDLE || state.pgsSubtitleImage != VK_NULL_HANDLE) {
            vkQueueWaitIdle(state.vkQueue);
        }
        if (state.pgsSubtitleImageView != VK_NULL_HANDLE) {
            vkDestroyImageView(state.vkDevice, state.pgsSubtitleImageView, nullptr);
            state.pgsSubtitleImageView = VK_NULL_HANDLE;
        }
        if (state.pgsSubtitleImage != VK_NULL_HANDLE) {
            vkDestroyImage(state.vkDevice, state.pgsSubtitleImage, nullptr);
            state.pgsSubtitleImage = VK_NULL_HANDLE;
        }
        if (state.pgsSubtitleImageMemory != VK_NULL_HANDLE) {
            vkFreeMemory(state.vkDevice, state.pgsSubtitleImageMemory, nullptr);
            state.pgsSubtitleImageMemory = VK_NULL_HANDLE;
        }
        // Gamma-coded palette colors drawn with the raw ui.frag: an sRGB view decodes on sampling so the eye
        // swapchain's sRGB encode round-trips to the source color.
        CreateUiImage(state, width, height, state.pgsSubtitleImage, state.pgsSubtitleImageMemory, state.pgsSubtitleImageView,
                      VK_FORMAT_R8G8B8A8_SRGB);
        state.pgsSubtitleTexWidth = width;
        state.pgsSubtitleTexHeight = height;
        state.pgsSubtitleReady = true;
    }

    if (state.pgsSubtitleDescriptorPool == VK_NULL_HANDLE) {
        VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1};
        VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        poolInfo.maxSets = 1;
        poolInfo.poolSizeCount = 1;
        poolInfo.pPoolSizes = &poolSize;
        VKR(vkCreateDescriptorPool(state.vkDevice, &poolInfo, nullptr, &state.pgsSubtitleDescriptorPool));

        VkDescriptorSetAllocateInfo dsAlloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dsAlloc.descriptorPool = state.pgsSubtitleDescriptorPool;
        dsAlloc.descriptorSetCount = 1;
        dsAlloc.pSetLayouts = &state.uiDescriptorSetLayout;
        VKR(vkAllocateDescriptorSets(state.vkDevice, &dsAlloc, &state.pgsSubtitleDescriptorSet));
    }

    VkDescriptorImageInfo imgInfo{};
    imgInfo.sampler = state.uiSampler;
    imgInfo.imageView = state.pgsSubtitleImageView;
    imgInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = state.pgsSubtitleDescriptorSet;
    write.dstBinding = 0;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &imgInfo;
    vkUpdateDescriptorSets(state.vkDevice, 1, &write, 0, nullptr);
}

static void EnsureTextSubtitleTexture(AppState& state, uint32_t width, uint32_t height) {
    if (!state.textSubtitleReady || state.textSubtitleTexWidth != width || state.textSubtitleTexHeight != height) {
        if (state.textSubtitleImageView != VK_NULL_HANDLE || state.textSubtitleImage != VK_NULL_HANDLE) {
            vkQueueWaitIdle(state.vkQueue);
        }
        if (state.textSubtitleImageView != VK_NULL_HANDLE) {
            vkDestroyImageView(state.vkDevice, state.textSubtitleImageView, nullptr);
            state.textSubtitleImageView = VK_NULL_HANDLE;
        }
        if (state.textSubtitleImage != VK_NULL_HANDLE) {
            vkDestroyImage(state.vkDevice, state.textSubtitleImage, nullptr);
            state.textSubtitleImage = VK_NULL_HANDLE;
        }
        if (state.textSubtitleImageMemory != VK_NULL_HANDLE) {
            vkFreeMemory(state.vkDevice, state.textSubtitleImageMemory, nullptr);
            state.textSubtitleImageMemory = VK_NULL_HANDLE;
        }
        // Android Canvas draws gamma-coded sRGB colors: use an sRGB view so ui.frag decodes on sample
        // and the eye swapchain's sRGB encode round-trips without double-gamma washing.
        CreateUiImage(state, width, height, state.textSubtitleImage, state.textSubtitleImageMemory,
                      state.textSubtitleImageView, VK_FORMAT_R8G8B8A8_SRGB);
        state.textSubtitleTexWidth = width;
        state.textSubtitleTexHeight = height;
        state.textSubtitleReady = true;
    }

    if (state.textSubtitleDescriptorPool == VK_NULL_HANDLE) {
        VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1};
        VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        poolInfo.maxSets = 1;
        poolInfo.poolSizeCount = 1;
        poolInfo.pPoolSizes = &poolSize;
        VKR(vkCreateDescriptorPool(state.vkDevice, &poolInfo, nullptr, &state.textSubtitleDescriptorPool));

        VkDescriptorSetAllocateInfo dsAlloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dsAlloc.descriptorPool = state.textSubtitleDescriptorPool;
        dsAlloc.descriptorSetCount = 1;
        dsAlloc.pSetLayouts = &state.uiDescriptorSetLayout;
        VKR(vkAllocateDescriptorSets(state.vkDevice, &dsAlloc, &state.textSubtitleDescriptorSet));
    }

    VkDescriptorImageInfo imgInfo{};
    imgInfo.sampler = state.uiSampler;
    imgInfo.imageView = state.textSubtitleImageView;
    imgInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = state.textSubtitleDescriptorSet;
    write.dstBinding = 0;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &imgInfo;
    vkUpdateDescriptorSets(state.vkDevice, 1, &write, 0, nullptr);
}

static void RequestKotlinSubtitleRasterize(
    AppState& state,
    uint64_t seq,
    const char* utf8Text,
    size_t textLen,
    uint32_t alignment,
    float playResY,
    const vrplayer::AssSpanFfi* spans,
    uint32_t spanCount) {
    android_app* app = state.app;
    if (!app || !app->activity || !app->activity->vm || !utf8Text || textLen == 0) return;

    JNIEnv* env = nullptr;
    bool attached = false;
    if (app->activity->vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_EDETACHED) {
        if (app->activity->vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return;
        attached = true;
    }
    if (env) {
        jobject activityObj = app->activity->clazz;
        jclass vrActivityClass = env->GetObjectClass(activityObj);
        jmethodID method = env->GetStaticMethodID(
            vrActivityClass, "requestSubtitleRasterize", "(Lcom/tucavr/VRActivity;J[BIF[I)V");
        if (method) {
            // Pass raw UTF-8 bytes via jbyteArray rather than NewStringUTF so 4-byte Unicode
            // codepoints (emojis) never violate ART's Modified UTF-8 check.
            jbyteArray jTextBytes = env->NewByteArray(static_cast<jsize>(textLen));
            if (jTextBytes) {
                env->SetByteArrayRegion(
                    jTextBytes, 0, static_cast<jsize>(textLen), reinterpret_cast<const jbyte*>(utf8Text));

                jintArray jSpans = nullptr;
                if (spans && spanCount > 0) {
                    constexpr int kStride = 5;
                    std::vector<jint> packed(static_cast<size_t>(spanCount) * kStride);
                    for (uint32_t i = 0; i < spanCount; ++i) {
                        const auto& s = spans[i];
                        const uint32_t argb = (static_cast<uint32_t>(s.a) << 24) |
                                              (static_cast<uint32_t>(s.r) << 16) |
                                              (static_cast<uint32_t>(s.g) << 8) |
                                              static_cast<uint32_t>(s.b);
                        const jint flags = (s.bold ? 1 : 0) | (s.italic ? 2 : 0);
                        int32_t fontBits = 0;
                        memcpy(&fontBits, &s.font_size, sizeof(fontBits));
                        packed[i * kStride + 0] = static_cast<jint>(s.char_offset);
                        packed[i * kStride + 1] = static_cast<jint>(s.char_length);
                        packed[i * kStride + 2] = static_cast<jint>(argb);
                        packed[i * kStride + 3] = flags;
                        packed[i * kStride + 4] = static_cast<jint>(fontBits);
                    }
                    jSpans = env->NewIntArray(static_cast<jsize>(packed.size()));
                    if (jSpans) {
                        env->SetIntArrayRegion(jSpans, 0, static_cast<jsize>(packed.size()), packed.data());
                    }
                }

                env->CallStaticVoidMethod(
                    vrActivityClass, method, activityObj, static_cast<jlong>(seq), jTextBytes,
                    static_cast<jint>(alignment), static_cast<jfloat>(playResY), jSpans);
                if (env->ExceptionCheck()) {
                    env->ExceptionClear();
                    LOGE("requestSubtitleRasterize threw a Java exception");
                }
                if (jSpans) env->DeleteLocalRef(jSpans);
                env->DeleteLocalRef(jTextBytes);
            }
        } else {
            env->ExceptionClear();
            LOGE("requestSubtitleRasterize NOT FOUND");
        }
        env->DeleteLocalRef(vrActivityClass);
    }
    if (attached) {
        app->activity->vm->DetachCurrentThread();
    }
}

// Polls active PGS / ASS / text subtitle once per frame BEFORE the eye render pass so all
// VkImage recreations and staging uploads happen outside vkCmdBeginRenderPass.
static void UpdateSubtitlesForFrame(AppState& state) {
    if (state.uiPipeline == VK_NULL_HANDLE || state.videoVertexBuffer == VK_NULL_HANDLE) {
        state.pgsActiveThisFrame = false;
        state.textSubtitleVisible = false;
        return;
    }

    // 1. PGS bitmap subtitles take precedence when active.
    vrplayer::PgsSubtitleInfo pgsInfo{};
    if (get_active_pgs_info(&pgsInfo.x, &pgsInfo.y, &pgsInfo.width, &pgsInfo.height,
                            &pgsInfo.screen_width, &pgsInfo.screen_height)) {
        state.pgsActiveThisFrame = true;
        state.activePgsInfo = pgsInfo;
        if (!state.requestedTextSubtitleKey.empty() || state.textSubtitleVisible) {
            state.requestedTextSubtitleKey.clear();
            state.textSubtitleVisible = false;
            g_textSubtitleSeq.fetch_add(1, std::memory_order_acq_rel);
        }

        const uint64_t currentPgsId = get_active_pgs_id();
        if (currentPgsId != state.lastPgsId || !state.pgsSubtitleReady ||
            state.pgsSubtitleTexWidth != pgsInfo.width || state.pgsSubtitleTexHeight != pgsInfo.height) {
            EnsurePgsSubtitleTexture(state, pgsInfo.width, pgsInfo.height);
            std::vector<uint8_t> pgsRgba(static_cast<size_t>(pgsInfo.width) * pgsInfo.height * 4);
            const uint32_t copied = copy_active_pgs_rgba(pgsRgba.data(), pgsRgba.size());
            if (copied > 0) {
                UpdateUiImageFromBytes(state, pgsRgba.data(), pgsInfo.width, pgsInfo.height, state.pgsSubtitleImage);
                state.lastPgsId = currentPgsId;
            }
        }
        return;
    }
    state.pgsActiveThisFrame = false;
    state.lastPgsId = 0;

    // 2. Query ASS or plain text cue from Rust.
    vrplayer::AssSubtitleInfo assInfo{};
    char subTextBuf[2048];
    subTextBuf[0] = '\0';
    vrplayer::AssSpanFfi assSpans[64];
    const bool hasAss = get_active_ass_info(&assInfo, subTextBuf, sizeof(subTextBuf), assSpans, 64);

    size_t textLen = 0;
    uint32_t alignment = 2;
    uint32_t spanCount = 0;
    if (hasAss) {
        textLen = strlen(subTextBuf);
        alignment = assInfo.alignment;
        spanCount = assInfo.span_count;
    } else {
        textLen = get_active_subtitle_text(subTextBuf, sizeof(subTextBuf));
        assInfo.alignment = 2;
        assInfo.has_pos = 0;
        assInfo.start_ms = 0;
    }

    if (textLen == 0) {
        // Only hide: a CONTROLLER try_lock miss in the bridge also reads as "no cue". Keeping the
        // requested key, its pending raster and the uploaded texture lets the same cue show again
        // on the next frame without another Kotlin round-trip.
        state.textSubtitleVisible = false;
        return;
    }

    std::string cueKey;
    cueKey.reserve(textLen + 32);
    cueKey.push_back(hasAss ? 'A' : 'T');
    cueKey.push_back('|');
    cueKey.append(std::to_string(alignment));
    cueKey.push_back('|');
    cueKey.append(std::to_string(assInfo.start_ms));
    cueKey.push_back('|');
    cueKey.append(subTextBuf, textLen);

    if (cueKey != state.requestedTextSubtitleKey) {
        state.requestedTextSubtitleKey = std::move(cueKey);
        state.lastSubtitleStartMs = assInfo.start_ms;
        state.currentAssAlignment = alignment;
        state.currentAssHasPos = hasAss && (assInfo.has_pos != 0);
        state.currentAssPosX = assInfo.pos_x;
        state.currentAssPosY = assInfo.pos_y;
        state.currentAssPlayResX = assInfo.play_res_x;
        state.currentAssPlayResY = assInfo.play_res_y;

        const uint64_t seq = g_textSubtitleSeq.fetch_add(1, std::memory_order_acq_rel) + 1;
        RequestKotlinSubtitleRasterize(state, seq, subTextBuf, textLen, alignment,
                                       hasAss ? assInfo.play_res_y : 0.0f, hasAss ? assSpans : nullptr,
                                       spanCount);
    }

    // 3. Upload completed raster bitmap if it matches the latest requested cue.
    if (g_textSubtitleDirty.exchange(false, std::memory_order_acq_rel)) {
        std::vector<uint8_t> rgba;
        uint32_t w = 0, h = 0;
        uint64_t readySeq = 0;
        {
            std::lock_guard<std::mutex> lock(g_textSubtitleMutex);
            rgba.swap(g_textSubtitleRgba);
            w = g_textSubtitleWidth;
            h = g_textSubtitleHeight;
            readySeq = g_textSubtitleReadySeq;
        }
        if (readySeq == g_textSubtitleSeq.load(std::memory_order_acquire) &&
            !rgba.empty() && w > 0 && h > 0 && rgba.size() >= static_cast<size_t>(w) * h * 4) {
            EnsureTextSubtitleTexture(state, w, h);
            UpdateUiImageFromBytes(state, rgba.data(), w, h, state.textSubtitleImage);
            // A matching seq means the raster belongs to the currently requested key: every new
            // request and every key reset bumps g_textSubtitleSeq.
            state.uploadedTextSubtitleKey = state.requestedTextSubtitleKey;
        }
    }

    state.textSubtitleVisible =
        state.textSubtitleReady && state.uploadedTextSubtitleKey == state.requestedTextSubtitleKey;
}

static void DrawSubtitleQuad(AppState& state, VkCommandBuffer cmd, const Mat4& proj, const Mat4& view,
                             XrVector3f headCenter, VkDescriptorSet descriptorSet,
                             float posX, float posY, float scaleX, float scaleY) {
    const bool sphereMode = IsSphereMode(state.screenMode);
    Mat4 model;
    if (sphereMode) {
        Mat4 trans = Mat4Multiply(
            Mat4Translation(headCenter.x, headCenter.y, headCenter.z),
            Mat4Multiply(state.sceneOrientationMatrix, Mat4Translation(posX, posY, -2.2f)));
        model = Mat4Multiply(trans, Mat4Scale(scaleX, scaleY, 1.0f));
    } else {
        SceneTransforms scene = ComputeSceneTransforms(state, headCenter);
        const auto curParams = vrplayer::ComputeCurvedScreenParams(
            state.screenCurvature, state.screenScaleX, state.screenScaleY);
        const auto curvedPos = vrplayer::ProjectToCurvedScreen(curParams, posX, 0.04f);
        Mat4 rot = (curvedPos.yaw != 0.0f) ? Mat4RotationY(curvedPos.yaw) : Mat4Identity();
        Mat4 trans = Mat4Multiply(
            scene.screenModelNoScale,
            Mat4Multiply(Mat4Translation(curvedPos.x, posY, curvedPos.z), rot));
        model = Mat4Multiply(trans, Mat4Scale(scaleX, scaleY, 1.0f));
    }

    Mat4 mvp = Mat4Multiply(Mat4Multiply(proj, view), model);

    VkDeviceSize offset = 0;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, state.uiPipeline);
    vkCmdBindVertexBuffers(cmd, 0, 1, &state.videoVertexBuffer, &offset);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
        state.uiPipelineLayout, 0, 1, &descriptorSet, 0, nullptr);

    UiPushConstants upc{};
    upc.mvp = mvp;
    upc.alpha = 1.0f;
    vkCmdPushConstants(cmd, state.uiPipelineLayout,
        VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(upc), &upc);
    vkCmdDraw(cmd, 4, 1, 0, 0);
    CountDrawCall(4);
}

static void DrawSubtitles(AppState& state, VkCommandBuffer cmd, const Mat4& proj, const Mat4& view, XrVector3f headCenter) {
    if (state.uiPipeline == VK_NULL_HANDLE || state.videoVertexBuffer == VK_NULL_HANDLE) {
        return;
    }

    const bool sphereMode = IsSphereMode(state.screenMode);

    if (state.pgsActiveThisFrame && state.pgsSubtitleReady) {
        float quadPosX = 0.0f, quadPosY = 0.0f, quadScaleX = 0.0f, quadScaleY = 0.0f;
        if (vrplayer::ComputePgsQuadBounds(state.activePgsInfo, state.screenScaleX, state.screenScaleY, sphereMode,
                                           quadPosX, quadPosY, quadScaleX, quadScaleY)) {
            DrawSubtitleQuad(state, cmd, proj, view, headCenter, state.pgsSubtitleDescriptorSet,
                             quadPosX, quadPosY,
                             quadScaleX * state.subtitleScale, quadScaleY * state.subtitleScale);
        }
        return;
    }

    if (!state.textSubtitleVisible || !state.textSubtitleReady) {
        return;
    }

    vrplayer::AssSubtitleInfo currentInfo{};
    currentInfo.alignment = state.currentAssAlignment;
    currentInfo.has_pos = state.currentAssHasPos ? 1 : 0;
    currentInfo.pos_x = state.currentAssPosX;
    currentInfo.pos_y = state.currentAssPosY;
    currentInfo.play_res_x = state.currentAssPlayResX;
    currentInfo.play_res_y = state.currentAssPlayResY;

    float subPosX = 0.0f, subPosY = 0.0f, subScaleX = 0.0f, subScaleY = 0.0f;
    if (vrplayer::ComputeTextSubtitleQuadBounds(
            state.textSubtitleTexWidth, state.textSubtitleTexHeight, currentInfo,
            state.screenScaleX, state.screenScaleY, state.subtitleScale, sphereMode,
            subPosX, subPosY, subScaleX, subScaleY)) {
        DrawSubtitleQuad(state, cmd, proj, view, headCenter, state.textSubtitleDescriptorSet,
                         subPosX, subPosY, subScaleX, subScaleY);
    }
}

void CreateCommandResources(AppState& state) {
    VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = state.vkQueueFamilyIndex;
    VKR(vkCreateCommandPool(state.vkDevice, &poolInfo, nullptr, &state.vkCommandPool));

    for (uint32_t f = 0; f < AppState::kMaxFramesInFlight; f++) {
        VkCommandBufferAllocateInfo allocInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        allocInfo.commandPool = state.vkCommandPool;
        allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocInfo.commandBufferCount = kEyeCount;
        VKR(vkAllocateCommandBuffers(state.vkDevice, &allocInfo, state.commandBuffers[f]));

        VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        VKR(vkCreateFence(state.vkDevice, &fenceInfo, nullptr, &state.inFlightFences[f]));
    }

    // Command buffer para cópia zero-copy de texturas de UI (R-06)
    VkCommandBufferAllocateInfo copyAlloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    copyAlloc.commandPool = state.vkCommandPool;
    copyAlloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    copyAlloc.commandBufferCount = 1;
    VKR(vkAllocateCommandBuffers(state.vkDevice, &copyAlloc, &state.uiCopyCmd));

    // F0: Query pool para timestamps de GPU (2 timestamps por olho por frame in flight)
    VkQueryPoolCreateInfo queryPoolInfo{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    queryPoolInfo.queryType = VK_QUERY_TYPE_TIMESTAMP;
    queryPoolInfo.queryCount = AppState::kMaxFramesInFlight * kEyeCount * 2;
    VKR(vkCreateQueryPool(state.vkDevice, &queryPoolInfo, nullptr, &state.queryPool));
}

// Estagio 2: limpa o fundo (mesmo azul do Estagio 1, por continuidade
// visual entre estagios) e desenha o quad estatico por cima via o pipeline
// grafico. Usado como fallback quando nao ha frame de video disponivel.
// vkQueueWaitIdle por frame continua deliberadamente ingenuo —
// performance so importa a partir do Estagio 3+.
// helper para desenhar os paineis de UI/Controles (Estagio 4) por cima do video ou do fallback
//
// `headCenter` DEVE ser o mesmo valor (ponto medio dos dois olhos) usado por
// UpdateInteraction e passado igual pros dois olhos — usar views[eye].pose
// aqui faz o billboard girar de forma diferente por olho (~6cm de diferenca
// entre as posicoes), quebrando a disparidade estereo do painel (achado da
// revisao pos-migracao Vulkan).
// helper para desenhar elementos 3D na camada de projeção (laser e feedback).
// Os painéis 2D (UI, Controles, Modal) e o retículo agora são submetidos diretamente
// como XrCompositionLayerQuad no xrEndFrame (R-01) para máxima nitidez de texto.
static void DrawUiQuads(AppState& state, VkCommandBuffer cmd, const Mat4& proj, const Mat4& view, XrVector3f headCenter) {
    VkDeviceSize offset = 0;
    SceneTransforms scene = ComputeSceneTransforms(state, headCenter);

    // O raio laser (beam) agora é renderizado como XrCompositionLayerQuad diretamente
    // no compositor OpenXR (ver RenderFrame), garantindo que fique à frente de todos os painéis 2D (R-01).

    // Posicao/orientacao da tela, mas sem a escala dela: o icone tem tamanho
    // fixo. Por ultimo pra nao ser encoberto (pipelines aqui sao sem depth).
    if (state.feedbackAlpha > 0.01f && state.feedbackKind != vrplayer::FeedbackKind::None) {
        const uint32_t kindIndex = static_cast<uint32_t>(state.feedbackKind);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, state.feedbackPipeline);
        vkCmdBindVertexBuffers(cmd, 0, 1, &state.feedbackVertexBuffer, &offset);

        Mat4 feedbackModel = Mat4Multiply(
            Mat4Multiply(scene.screenModelNoScale,
                         Mat4Translation(0.0f, 0.0f, vrplayer::kFeedbackDepthOffset)),
            Mat4Scale(vrplayer::kFeedbackScale, vrplayer::kFeedbackScale, 1.0f));

        QuadPushConstants feedbackPush{};
        feedbackPush.mvp = Mat4Multiply(Mat4Multiply(proj, view), feedbackModel);
        feedbackPush.color[0] = 1.0f;
        feedbackPush.color[1] = 1.0f;
        feedbackPush.color[2] = 1.0f;
        feedbackPush.color[3] = state.feedbackAlpha;
        vkCmdPushConstants(cmd, state.pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT,
            0, sizeof(feedbackPush), &feedbackPush);

        vkCmdDraw(cmd, state.feedbackVertexCount[kindIndex], 1,
                  state.feedbackFirstVertex[kindIndex], 0);
        CountDrawCall(state.feedbackVertexCount[kindIndex]);
    }

    // Subtitles: PGS bitmaps and Canvas-rasterized text/ASS
    DrawSubtitles(state, cmd, proj, view, headCenter);
}

// Fase 0.3 Seção 2: alpha do clear do eye buffer. Com passthrough ativo o
// fundo (tudo que não é o quad/esfera de vídeo) precisa ser transparente
// (alpha 0) pra o compositor revelar o mundo real atrás; sem passthrough,
// alpha 1 (opaco), comportamento histórico.
static inline float PassthroughEnvAlpha(const AppState& state) {
    return state.passthroughActive ? 0.0f : 1.0f;
}

// Helper: uploads static geometry (environment mesh, particles) into DEVICE_LOCAL GPU memory via a temporary staging buffer.
static void UploadBufferToDeviceLocal(
    AppState& state, const void* data, VkDeviceSize size, VkBufferUsageFlags usage,
    VkBuffer& outBuffer, VkDeviceMemory& outMemory) {
    VkBuffer stagingBuf = VK_NULL_HANDLE;
    VkDeviceMemory stagingMem = VK_NULL_HANDLE;

    VkBufferCreateInfo stagingInfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    stagingInfo.size = size;
    stagingInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    stagingInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VKR(vkCreateBuffer(state.vkDevice, &stagingInfo, nullptr, &stagingBuf));

    VkMemoryRequirements smr{};
    vkGetBufferMemoryRequirements(state.vkDevice, stagingBuf, &smr);
    VkMemoryAllocateInfo sai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    sai.allocationSize = smr.size;
    sai.memoryTypeIndex = FindMemoryType(
        state, smr.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VKR(vkAllocateMemory(state.vkDevice, &sai, nullptr, &stagingMem));
    VKR(vkBindBufferMemory(state.vkDevice, stagingBuf, stagingMem, 0));

    void* mapped = nullptr;
    VKR(vkMapMemory(state.vkDevice, stagingMem, 0, size, 0, &mapped));
    std::memcpy(mapped, data, static_cast<size_t>(size));
    vkUnmapMemory(state.vkDevice, stagingMem);

    VkBufferCreateInfo dstInfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    dstInfo.size = size;
    dstInfo.usage = usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    dstInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VKR(vkCreateBuffer(state.vkDevice, &dstInfo, nullptr, &outBuffer));

    VkMemoryRequirements dmr{};
    vkGetBufferMemoryRequirements(state.vkDevice, outBuffer, &dmr);
    VkMemoryAllocateInfo dai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    dai.allocationSize = dmr.size;
    dai.memoryTypeIndex = FindMemoryType(state, dmr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VKR(vkAllocateMemory(state.vkDevice, &dai, nullptr, &outMemory));
    VKR(vkBindBufferMemory(state.vkDevice, outBuffer, outMemory, 0));

    VkCommandBufferAllocateInfo cbAlloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbAlloc.commandPool = state.vkCommandPool;
    cbAlloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbAlloc.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VKR(vkAllocateCommandBuffers(state.vkDevice, &cbAlloc, &cmd));

    VkCommandBufferBeginInfo beginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VKR(vkBeginCommandBuffer(cmd, &beginInfo));

    VkBufferCopy copyRegion{};
    copyRegion.size = size;
    vkCmdCopyBuffer(cmd, stagingBuf, outBuffer, 1, &copyRegion);

    VKR(vkEndCommandBuffer(cmd));
    VkSubmitInfo submitInfo{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &cmd;
    VKR(vkQueueSubmit(state.vkQueue, 1, &submitInfo, VK_NULL_HANDLE));
    VKR(vkQueueWaitIdle(state.vkQueue));

    vkFreeCommandBuffers(state.vkDevice, state.vkCommandPool, 1, &cmd);
    vkDestroyBuffer(state.vkDevice, stagingBuf, nullptr);
    vkFreeMemory(state.vkDevice, stagingMem, nullptr);
}

// Ambientes Virtuais 3D (Fase 0.3 §1 / Fase 0.5 §3)
struct EnvironmentPushConstants {
    Mat4 mvp;
    XrVector4f baseColorFactor; // linear RGBA
    XrVector4f emissiveFactor;  // linear RGB (* emissiveStrength), w: metallicFactor
    XrVector4f materialParams;  // x: roughnessFactor, y: occlusionStrength, z: unlitFlag, w: hasEmissiveTex
};
static_assert(sizeof(EnvironmentPushConstants) == 112, "EnvironmentPushConstants must stay <= 128 bytes");

struct EnvironmentSceneUbo {
    XrVector4f cameraPosLocal;    // xyz: eye pos in env local space, w: timeSeconds
    XrVector4f screenCenterLocal; // xyz: screen center in env local space, w: screenGlowIntensity
    XrVector4f screenRightLocal;  // xyz: screen half-width axis in local space, w: envBrightnessLinear
    XrVector4f screenUpLocal;     // xyz: screen half-height axis in local space, w: ambientHemiStrength
    XrVector4f screenNormalLocal; // xyz: screen front normal in local space, w: emissiveScale
    XrVector4f keyLightDirInt;    // xyz: normalized key light dir, w: keyIntensity
    XrVector4f keyLightColor;     // rgb: linear key color, w: skyAmbientIntensity
    XrVector4f hemiGroundColor;   // rgb: linear ground ambient color, w: reserved
};
static_assert(sizeof(EnvironmentSceneUbo) == 128, "EnvironmentSceneUbo must match std140 layout");

struct ParticlesPushConstants {
    Mat4 mvp;
    XrVector4f tintColor;
    XrVector4f glowParams; // x: screenGlow, y: brightnessLinear, z: timeSeconds, w: reserved
    XrVector4f screenPos;
};
static_assert(sizeof(ParticlesPushConstants) == 112, "ParticlesPushConstants must stay <= 128 bytes");

// glTF textures default to REPEAT wrapping, unlike the clamped UI sampler.
// Material descriptor set (set = 1): binding 0 = baseColor, binding 1 = ORM (AO/Rough/Metal), binding 2 = emissive.
static void CreateEnvironmentTextureLayout(AppState& state) {
    if (state.envTextureSetLayout != VK_NULL_HANDLE) return;

    VkSamplerCreateInfo samplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    samplerInfo.magFilter = VK_FILTER_LINEAR;
    samplerInfo.minFilter = VK_FILTER_LINEAR;
    samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    samplerInfo.anisotropyEnable = state.supportsAnisotropy ? VK_TRUE : VK_FALSE;
    samplerInfo.maxAnisotropy = state.supportsAnisotropy ? 4.0f : 1.0f;
    samplerInfo.maxLod = VK_LOD_CLAMP_NONE;
    VKR(vkCreateSampler(state.vkDevice, &samplerInfo, nullptr, &state.envTextureSampler));

    VkDescriptorSetLayoutBinding bindings[3]{};
    for (uint32_t b = 0; b < 3; ++b) {
        bindings[b].binding = b;
        bindings[b].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bindings[b].descriptorCount = 1;
        bindings[b].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        bindings[b].pImmutableSamplers = &state.envTextureSampler;
    }

    VkDescriptorSetLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    layoutInfo.bindingCount = 3;
    layoutInfo.pBindings = bindings;
    VKR(vkCreateDescriptorSetLayout(state.vkDevice, &layoutInfo, nullptr, &state.envTextureSetLayout));
}

// Scene descriptor set (set = 0): binding 0 = screenAmbientTexture, binding 1 = dynamic EnvironmentSceneUbo.
static void CreateEnvironmentSceneResources(AppState& state) {
    if (state.envSceneSetLayout != VK_NULL_HANDLE) return;

    VkPhysicalDeviceProperties devProps{};
    vkGetPhysicalDeviceProperties(state.vkPhysicalDevice, &devProps);
    const uint32_t align = std::max<uint32_t>(
        256u, static_cast<uint32_t>(devProps.limits.minUniformBufferOffsetAlignment));
    const uint32_t uboSize = static_cast<uint32_t>(sizeof(EnvironmentSceneUbo));
    state.envSceneUboStride = ((uboSize + align - 1u) / align) * align;

    const VkDeviceSize totalUboSize =
        static_cast<VkDeviceSize>(state.envSceneUboStride) * AppState::kMaxFramesInFlight * kEyeCount;
    VkBufferCreateInfo bufInfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bufInfo.size = totalUboSize;
    bufInfo.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    bufInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VKR(vkCreateBuffer(state.vkDevice, &bufInfo, nullptr, &state.envSceneUboBuffer));

    VkMemoryRequirements mr{};
    vkGetBufferMemoryRequirements(state.vkDevice, state.envSceneUboBuffer, &mr);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = FindMemoryType(
        state, mr.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VKR(vkAllocateMemory(state.vkDevice, &mai, nullptr, &state.envSceneUboMemory));
    VKR(vkBindBufferMemory(state.vkDevice, state.envSceneUboBuffer, state.envSceneUboMemory, 0));
    VKR(vkMapMemory(state.vkDevice, state.envSceneUboMemory, 0, totalUboSize, 0, &state.envSceneUboMapped));
    std::memset(state.envSceneUboMapped, 0, static_cast<size_t>(totalUboSize));

    // 1x1 black fallback image for screenAmbientTexture if ambientRenderPass is unavailable.
    const uint8_t blackPixel[4] = {0, 0, 0, 255};
    CreateUiImage(state, 1, 1, state.envBlackImage, state.envBlackMemory, state.envBlackView,
                  VK_FORMAT_R8G8B8A8_UNORM, 1);
    UpdateUiImageFromBytes(state, blackPixel, 1, 1, state.envBlackImage, sizeof(blackPixel), 1);

    VkDescriptorSetLayoutBinding bindings[2]{};
    bindings[0].binding = 0;
    bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[0].descriptorCount = 1;
    bindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    bindings[0].pImmutableSamplers = &state.uiSampler;

    bindings[1].binding = 1;
    bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    bindings[1].descriptorCount = 1;
    bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

    VkDescriptorSetLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    layoutInfo.bindingCount = 2;
    layoutInfo.pBindings = bindings;
    VKR(vkCreateDescriptorSetLayout(state.vkDevice, &layoutInfo, nullptr, &state.envSceneSetLayout));

    VkDescriptorPoolSize poolSizes[2] = {
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 2},
    };
    VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    poolInfo.maxSets = 2;
    poolInfo.poolSizeCount = 2;
    poolInfo.pPoolSizes = poolSizes;
    VKR(vkCreateDescriptorPool(state.vkDevice, &poolInfo, nullptr, &state.envSceneDescriptorPool));

    VkDescriptorSetLayout layouts[2] = {state.envSceneSetLayout, state.envSceneSetLayout};
    VkDescriptorSetAllocateInfo allocInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocInfo.descriptorPool = state.envSceneDescriptorPool;
    allocInfo.descriptorSetCount = 2;
    allocInfo.pSetLayouts = layouts;
    VKR(vkAllocateDescriptorSets(state.vkDevice, &allocInfo, state.envSceneDescriptorSet.data()));
}

static void UpdateEnvironmentSceneDescriptors(AppState& state) {
    if (state.envSceneDescriptorSet[0] == VK_NULL_HANDLE) return;

    for (int i = 0; i < 2; ++i) {
        VkImageView ambView = (state.ambientImageView[i] != VK_NULL_HANDLE)
            ? state.ambientImageView[i]
            : state.envBlackView;

        VkDescriptorImageInfo imgInfo{};
        imgInfo.imageView = ambView;
        imgInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        VkDescriptorBufferInfo bufInfo{};
        bufInfo.buffer = state.envSceneUboBuffer;
        bufInfo.offset = 0;
        bufInfo.range = sizeof(EnvironmentSceneUbo);

        VkWriteDescriptorSet writes[2]{};
        writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[0].dstSet = state.envSceneDescriptorSet[i];
        writes[0].dstBinding = 0;
        writes[0].descriptorCount = 1;
        writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[0].pImageInfo = &imgInfo;

        writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[1].dstSet = state.envSceneDescriptorSet[i];
        writes[1].dstBinding = 1;
        writes[1].descriptorCount = 1;
        writes[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        writes[1].pBufferInfo = &bufInfo;

        vkUpdateDescriptorSets(state.vkDevice, 2, writes, 0, nullptr);
    }
}

static void CreateEnvironmentPipeline(AppState& state) {
    VkShaderModule vertModule = CreateShaderModule(state, kEnvironmentVertSpirv, kEnvironmentVertSpirv_size);
    VkShaderModule fragModule = CreateShaderModule(state, kEnvironmentFragSpirv, kEnvironmentFragSpirv_size);

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertModule;
    stages[0].pName = "main";
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragModule;
    stages[1].pName = "main";

    VkVertexInputBindingDescription bindingDesc{};
    bindingDesc.binding = 0;
    bindingDesc.stride = sizeof(EnvironmentVertex);
    bindingDesc.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

    VkVertexInputAttributeDescription attrDesc[4]{};
    attrDesc[0].location = 0;
    attrDesc[0].binding = 0;
    attrDesc[0].format = VK_FORMAT_R32G32B32_SFLOAT;
    attrDesc[0].offset = offsetof(EnvironmentVertex, pos);

    attrDesc[1].location = 1;
    attrDesc[1].binding = 0;
    attrDesc[1].format = VK_FORMAT_R32G32B32_SFLOAT;
    attrDesc[1].offset = offsetof(EnvironmentVertex, normal);

    attrDesc[2].location = 2;
    attrDesc[2].binding = 0;
    attrDesc[2].format = VK_FORMAT_R32G32B32A32_SFLOAT;
    attrDesc[2].offset = offsetof(EnvironmentVertex, color);

    attrDesc[3].location = 3;
    attrDesc[3].binding = 0;
    attrDesc[3].format = VK_FORMAT_R32G32_SFLOAT;
    attrDesc[3].offset = offsetof(EnvironmentVertex, uv);

    VkPipelineVertexInputStateCreateInfo vertexInput{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vertexInput.vertexBindingDescriptionCount = 1;
    vertexInput.pVertexBindingDescriptions = &bindingDesc;
    vertexInput.vertexAttributeDescriptionCount = 4;
    vertexInput.pVertexAttributeDescriptions = attrDesc;

    VkPipelineInputAssemblyStateCreateInfo inputAssembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineViewportStateCreateInfo viewportState{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewportState.viewportCount = 1;
    viewportState.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo rasterizer{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rasterizer.polygonMode = VK_POLYGON_MODE_FILL;
    rasterizer.cullMode = VK_CULL_MODE_BACK_BIT;
    rasterizer.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rasterizer.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo multisampling{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisampling.rasterizationSamples = state.msaaSamples;

    VkPipelineColorBlendAttachmentState colorBlendAttachment{};
    colorBlendAttachment.blendEnable = VK_FALSE;
    colorBlendAttachment.colorWriteMask =
        VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
        VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

    VkPipelineColorBlendStateCreateInfo colorBlending{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    colorBlending.attachmentCount = 1;
    colorBlending.pAttachments = &colorBlendAttachment;

    VkDynamicState dynamicStates[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamicState{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamicState.dynamicStateCount = 2;
    dynamicState.pDynamicStates = dynamicStates;

    VkPushConstantRange pushConstantRange{};
    pushConstantRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    pushConstantRange.offset = 0;
    pushConstantRange.size = sizeof(EnvironmentPushConstants);

    // Set 0 = scene ambient texture + EnvironmentSceneUbo, Set 1 = material textures (baseColor, ORM, emissive).
    CreateEnvironmentSceneResources(state);
    CreateEnvironmentTextureLayout(state);
    const VkDescriptorSetLayout setLayouts[2] = {state.envSceneSetLayout, state.envTextureSetLayout};
    VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layoutInfo.setLayoutCount = 2;
    layoutInfo.pSetLayouts = setLayouts;
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges = &pushConstantRange;

    VKR(vkCreatePipelineLayout(state.vkDevice, &layoutInfo, nullptr, &state.envPipelineLayout));

    VkPipelineDepthStencilStateCreateInfo depthStencil{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    depthStencil.depthTestEnable = VK_TRUE;
    depthStencil.depthWriteEnable = VK_TRUE;
    depthStencil.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;

    VkGraphicsPipelineCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pipelineInfo.stageCount = 2;
    pipelineInfo.pStages = stages;
    pipelineInfo.pVertexInputState = &vertexInput;
    pipelineInfo.pInputAssemblyState = &inputAssembly;
    pipelineInfo.pViewportState = &viewportState;
    pipelineInfo.pRasterizationState = &rasterizer;
    pipelineInfo.pMultisampleState = &multisampling;
    pipelineInfo.pColorBlendState = &colorBlending;
    pipelineInfo.pDepthStencilState = &depthStencil;
    pipelineInfo.pDynamicState = &dynamicState;
    pipelineInfo.layout = state.envPipelineLayout;
    pipelineInfo.renderPass = state.renderPass;
    pipelineInfo.subpass = 0;

    VKR(vkCreateGraphicsPipelines(state.vkDevice, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &state.envPipeline));

    rasterizer.cullMode = VK_CULL_MODE_NONE;
    VKR(vkCreateGraphicsPipelines(
        state.vkDevice, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &state.envPipelineDoubleSided));

    vkDestroyShaderModule(state.vkDevice, fragModule, nullptr);
    vkDestroyShaderModule(state.vkDevice, vertModule, nullptr);

    UpdateEnvironmentSceneDescriptors(state);
    LOGI("Ambiente: pipelines Vulkan PBR de ambiente 3D criados com sucesso (single + double-sided)");
}

// Skybox Cósmico 360 (Fase 0.5 §3)
struct SkyboxPushConstants {
    Mat4 mvp;
    XrVector4f tintColor;
};

static void CreateSkyboxPipeline(AppState& state) {
    // 1. Dedicated equirectangular skybox sampler: REPEAT horizontally to eliminate the 360-degree seam,
    // CLAMP vertically to avoid pole bleeding, plus trilinear mipmaps + anisotropy.
    if (state.skyboxSampler == VK_NULL_HANDLE) {
        VkSamplerCreateInfo samplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        samplerInfo.magFilter = VK_FILTER_LINEAR;
        samplerInfo.minFilter = VK_FILTER_LINEAR;
        samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
        samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        samplerInfo.anisotropyEnable = state.supportsAnisotropy ? VK_TRUE : VK_FALSE;
        samplerInfo.maxAnisotropy = state.supportsAnisotropy ? 4.0f : 1.0f;
        samplerInfo.maxLod = VK_LOD_CLAMP_NONE;
        VKR(vkCreateSampler(state.vkDevice, &samplerInfo, nullptr, &state.skyboxSampler));
    }

    VkDescriptorSetLayoutBinding binding{};
    binding.binding         = 0;
    binding.descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    binding.descriptorCount = 1;
    binding.stageFlags      = VK_SHADER_STAGE_FRAGMENT_BIT;
    binding.pImmutableSamplers = &state.skyboxSampler;

    VkDescriptorSetLayoutCreateInfo dsLayout{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dsLayout.bindingCount = 1;
    dsLayout.pBindings    = &binding;
    VKR(vkCreateDescriptorSetLayout(state.vkDevice, &dsLayout, nullptr, &state.skyboxDescriptorSetLayout));

    // 2. Descriptor Pool
    VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2};
    VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    poolInfo.flags         = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    poolInfo.maxSets       = 2;
    poolInfo.poolSizeCount = 1;
    poolInfo.pPoolSizes    = &poolSize;
    VKR(vkCreateDescriptorPool(state.vkDevice, &poolInfo, nullptr, &state.skyboxDescriptorPool));

    // 3. Alocar Descriptor Set
    VkDescriptorSetAllocateInfo dsAlloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsAlloc.descriptorPool     = state.skyboxDescriptorPool;
    dsAlloc.descriptorSetCount = 1;
    dsAlloc.pSetLayouts        = &state.skyboxDescriptorSetLayout;
    VKR(vkAllocateDescriptorSets(state.vkDevice, &dsAlloc, &state.skyboxDescriptorSet));

    // 4. Pipeline Layout com Push Constants
    VkPushConstantRange pcRange{};
    pcRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    pcRange.offset     = 0;
    pcRange.size       = sizeof(SkyboxPushConstants);

    VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layoutInfo.setLayoutCount         = 1;
    layoutInfo.pSetLayouts            = &state.skyboxDescriptorSetLayout;
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges    = &pcRange;
    VKR(vkCreatePipelineLayout(state.vkDevice, &layoutInfo, nullptr, &state.skyboxPipelineLayout));

    // 5. Shader Modules
    VkShaderModule vertModule = CreateShaderModule(state, kSkyboxVertSpirv, kSkyboxVertSpirv_size);
    VkShaderModule fragModule = CreateShaderModule(state, kSkyboxFragSpirv, kSkyboxFragSpirv_size);

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[0].stage  = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertModule;
    stages[0].pName  = "main";
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[1].stage  = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragModule;
    stages[1].pName  = "main";

    // 6. Vertex Input (mesmo layout que SphereVertex: pos [0..2], uv [3..4])
    VkVertexInputBindingDescription bindingDesc{};
    bindingDesc.binding   = 0;
    bindingDesc.stride    = 5 * sizeof(float);
    bindingDesc.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

    VkVertexInputAttributeDescription attrDesc[2]{};
    attrDesc[0].location = 0;
    attrDesc[0].binding  = 0;
    attrDesc[0].format   = VK_FORMAT_R32G32B32_SFLOAT;
    attrDesc[0].offset   = 0;

    attrDesc[1].location = 1;
    attrDesc[1].binding  = 0;
    attrDesc[1].format   = VK_FORMAT_R32G32_SFLOAT;
    attrDesc[1].offset   = 3 * sizeof(float);

    VkPipelineVertexInputStateCreateInfo vertexInput{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vertexInput.vertexBindingDescriptionCount   = 1;
    vertexInput.pVertexBindingDescriptions      = &bindingDesc;
    vertexInput.vertexAttributeDescriptionCount = 2;
    vertexInput.pVertexAttributeDescriptions    = attrDesc;

    VkPipelineInputAssemblyStateCreateInfo inputAssembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineViewportStateCreateInfo viewportState{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewportState.viewportCount = 1;
    viewportState.scissorCount  = 1;

    VkPipelineRasterizationStateCreateInfo rasterizer{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rasterizer.polygonMode = VK_POLYGON_MODE_FILL;
    rasterizer.cullMode    = VK_CULL_MODE_NONE; // Visão de dentro da esfera
    rasterizer.frontFace   = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rasterizer.lineWidth   = 1.0f;

    VkPipelineMultisampleStateCreateInfo multisampling{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisampling.rasterizationSamples = state.msaaSamples;

    VkPipelineColorBlendAttachmentState colorBlendAttachment{};
    colorBlendAttachment.blendEnable    = VK_FALSE;
    colorBlendAttachment.colorWriteMask =
        VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
        VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

    VkPipelineColorBlendStateCreateInfo colorBlending{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    colorBlending.attachmentCount = 1;
    colorBlending.pAttachments    = &colorBlendAttachment;

    VkDynamicState dynamicStates[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamicState{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamicState.dynamicStateCount = 2;
    dynamicState.pDynamicStates    = dynamicStates;

    // Drawn AFTER opaque room + video geometry with gl_Position.xyww (z = 1.0): Early-Z rejects all occluded pixels.
    VkPipelineDepthStencilStateCreateInfo depthStencil{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    depthStencil.depthTestEnable = VK_TRUE;
    depthStencil.depthWriteEnable = VK_FALSE;
    depthStencil.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;

    VkGraphicsPipelineCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pipelineInfo.stageCount          = 2;
    pipelineInfo.pStages             = stages;
    pipelineInfo.pVertexInputState   = &vertexInput;
    pipelineInfo.pInputAssemblyState = &inputAssembly;
    pipelineInfo.pViewportState      = &viewportState;
    pipelineInfo.pRasterizationState = &rasterizer;
    pipelineInfo.pMultisampleState   = &multisampling;
    pipelineInfo.pColorBlendState    = &colorBlending;
    pipelineInfo.pDepthStencilState  = &depthStencil;
    pipelineInfo.pDynamicState       = &dynamicState;
    pipelineInfo.layout              = state.skyboxPipelineLayout;
    pipelineInfo.renderPass          = state.renderPass;
    pipelineInfo.subpass             = 0;

    VKR(vkCreateGraphicsPipelines(state.vkDevice, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &state.skyboxPipeline));

    vkDestroyShaderModule(state.vkDevice, fragModule, nullptr);
    vkDestroyShaderModule(state.vkDevice, vertModule, nullptr);

    LOGI("Skybox: pipeline Vulkan de Skybox 360 criado com sucesso (Early-Z + sRGB + REPEAT U)");
}

static void DestroyEnvironmentSkybox(AppState& state) {
    if (state.skyboxImageView != VK_NULL_HANDLE) {
        vkDestroyImageView(state.vkDevice, state.skyboxImageView, nullptr);
        state.skyboxImageView = VK_NULL_HANDLE;
    }
    if (state.skyboxImage != VK_NULL_HANDLE) {
        vkDestroyImage(state.vkDevice, state.skyboxImage, nullptr);
        state.skyboxImage = VK_NULL_HANDLE;
    }
    if (state.skyboxImageMemory != VK_NULL_HANDLE) {
        vkFreeMemory(state.vkDevice, state.skyboxImageMemory, nullptr);
        state.skyboxImageMemory = VK_NULL_HANDLE;
    }
    state.skyboxLoaded = false;
}

static bool FormatSupportsLinearBlitMipmaps(AppState& state, VkFormat format) {
    VkFormatProperties props{};
    vkGetPhysicalDeviceFormatProperties(state.vkPhysicalDevice, format, &props);
    const VkFormatFeatureFlags required =
        VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT |
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    return (props.optimalTilingFeatures & required) == required;
}

static void UploadSkyboxFromPixels(AppState& state, const uint8_t* pixels, uint32_t width, uint32_t height) {
    const uint32_t mipLevels = FormatSupportsLinearBlitMipmaps(state, VK_FORMAT_R8G8B8A8_SRGB)
                                   ? ComputeEnvironmentTextureMipLevels(width, height, false)
                                   : 1;
    CreateUiImage(state, width, height, state.skyboxImage, state.skyboxImageMemory, state.skyboxImageView,
                  VK_FORMAT_R8G8B8A8_SRGB, mipLevels);
    UpdateUiImageFromBytes(state, pixels, width, height, state.skyboxImage, 0, mipLevels);

    VkDescriptorImageInfo imgInfo{};
    imgInfo.imageView   = state.skyboxImageView;
    imgInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet          = state.skyboxDescriptorSet;
    write.dstBinding      = 0;
    write.descriptorCount = 1;
    write.descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo      = &imgInfo;
    vkUpdateDescriptorSets(state.vkDevice, 1, &write, 0, nullptr);
    state.skyboxLoaded = true;
}

static bool LoadEnvironmentSkybox(AppState& state, const std::string& skyboxAssetPath) {
    DestroyEnvironmentSkybox(state);

    if (skyboxAssetPath.empty() || !state.app || !state.app->activity || !state.app->activity->assetManager) {
        return false;
    }

    std::string fullPath = skyboxAssetPath;
    if (fullPath.rfind("environments/", 0) != 0) {
        fullPath = "environments/" + fullPath;
    }

    AAsset* asset = AAssetManager_open(state.app->activity->assetManager, fullPath.c_str(), AASSET_MODE_BUFFER);
    if (!asset) {
        LOGE("Skybox: Falha ao abrir asset '%s'", fullPath.c_str());
        return false;
    }

    size_t assetSize = static_cast<size_t>(AAsset_getLength(asset));
    const void* assetBuffer = AAsset_getBuffer(asset);
    if (!assetBuffer || assetSize == 0) {
        AAsset_close(asset);
        LOGE("Skybox: Buffer de asset invalido para '%s'", fullPath.c_str());
        return false;
    }

    int width = 0, height = 0, channels = 0;
    stbi_uc* pixels = stbi_load_from_memory(
        reinterpret_cast<const stbi_uc*>(assetBuffer),
        static_cast<int>(assetSize),
        &width, &height, &channels, 4);
    AAsset_close(asset);

    if (!pixels || width <= 0 || height <= 0) {
        LOGE("Skybox: Falha ao decodificar imagem PNG de '%s'", fullPath.c_str());
        if (pixels) stbi_image_free(pixels);
        return false;
    }

    LOGI("Skybox: Decodificado '%s' (%dx%d, 4 canais, sRGB + mipmaps)", fullPath.c_str(), width, height);
    UploadSkyboxFromPixels(state, pixels, static_cast<uint32_t>(width), static_cast<uint32_t>(height));
    stbi_image_free(pixels);
    LOGI("Skybox: '%s' carregado e vinculado com sucesso ao pipeline Vulkan", fullPath.c_str());
    return true;
}

static void DrawSkyboxIfLoaded(
    AppState& state, VkCommandBuffer cmd, const Mat4& proj, const Mat4& view) {
    if (!state.skyboxLoaded || state.skyboxPipeline == VK_NULL_HANDLE ||
        state.sphereVertexBuffer == VK_NULL_HANDLE || state.passthroughActive) {
        return;
    }

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, state.skyboxPipeline);
    vkCmdBindDescriptorSets(
        cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, state.skyboxPipelineLayout,
        0, 1, &state.skyboxDescriptorSet, 0, nullptr);

    VkDeviceSize offset = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &state.sphereVertexBuffer, &offset);
    vkCmdBindIndexBuffer(cmd, state.sphereIndexBuffer, 0, VK_INDEX_TYPE_UINT32);

    // Skybox rotates with scene orientation (yaw-only or 3DoF in Bed Mode), without translation
    Mat4 skyboxModel = state.sceneOrientationMatrix;
    Mat4 viewNoTrans = view;
    viewNoTrans.m[12] = 0.0f;
    viewNoTrans.m[13] = 0.0f;
    viewNoTrans.m[14] = 0.0f;

    const float skyboxGain = vrplayer::PerceptualBrightnessToLinear(get_environment_brightness());
    SkyboxPushConstants skyboxPc{};
    skyboxPc.mvp = Mat4Multiply(Mat4Multiply(proj, viewNoTrans), skyboxModel);
    skyboxPc.tintColor = {skyboxGain, skyboxGain, skyboxGain, 1.0f};

    vkCmdPushConstants(
        cmd, state.skyboxPipelineLayout,
        VK_SHADER_STAGE_VERTEX_BIT,
        0, sizeof(skyboxPc), &skyboxPc);

    vkCmdDrawIndexed(cmd, state.sphereIndexCount, 1, 0, 0, 0);
    CountDrawCall(state.sphereIndexCount);
}

// Partículas Cósmicas (Fase 0.5 §3 T3.3 / #54)
static void CreateParticlesPipeline(AppState& state) {
    VkShaderModule vertModule = CreateShaderModule(state, kParticlesVertSpirv, kParticlesVertSpirv_size);
    VkShaderModule fragModule = CreateShaderModule(state, kParticlesFragSpirv, kParticlesFragSpirv_size);

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertModule;
    stages[0].pName = "main";
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragModule;
    stages[1].pName = "main";

    VkVertexInputBindingDescription bindingDesc{};
    bindingDesc.binding = 0;
    bindingDesc.stride = sizeof(EnvironmentVertex);
    bindingDesc.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

    VkVertexInputAttributeDescription attrDesc[3]{};
    attrDesc[0].location = 0;
    attrDesc[0].binding = 0;
    attrDesc[0].format = VK_FORMAT_R32G32B32_SFLOAT;
    attrDesc[0].offset = offsetof(EnvironmentVertex, pos);

    attrDesc[1].location = 1;
    attrDesc[1].binding = 0;
    attrDesc[1].format = VK_FORMAT_R32G32B32_SFLOAT;
    attrDesc[1].offset = offsetof(EnvironmentVertex, normal);

    attrDesc[2].location = 2;
    attrDesc[2].binding = 0;
    attrDesc[2].format = VK_FORMAT_R32G32B32A32_SFLOAT;
    attrDesc[2].offset = offsetof(EnvironmentVertex, color);

    VkPipelineVertexInputStateCreateInfo vertexInput{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vertexInput.vertexBindingDescriptionCount = 1;
    vertexInput.pVertexBindingDescriptions = &bindingDesc;
    vertexInput.vertexAttributeDescriptionCount = 3;
    vertexInput.pVertexAttributeDescriptions = attrDesc;

    VkPipelineInputAssemblyStateCreateInfo inputAssembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineViewportStateCreateInfo viewportState{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewportState.viewportCount = 1;
    viewportState.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo rasterizer{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rasterizer.polygonMode = VK_POLYGON_MODE_FILL;
    rasterizer.cullMode = VK_CULL_MODE_NONE;
    rasterizer.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rasterizer.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo multisampling{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisampling.rasterizationSamples = state.msaaSamples;

    // Additive stardust blending: zero darkening halos and no fragment discard required.
    VkPipelineColorBlendAttachmentState colorBlendAttachment{};
    colorBlendAttachment.blendEnable = VK_TRUE;
    colorBlendAttachment.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    colorBlendAttachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
    colorBlendAttachment.colorBlendOp = VK_BLEND_OP_ADD;
    colorBlendAttachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
    colorBlendAttachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    colorBlendAttachment.alphaBlendOp = VK_BLEND_OP_ADD;
    colorBlendAttachment.colorWriteMask =
        VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
        VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

    VkPipelineColorBlendStateCreateInfo colorBlending{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    colorBlending.attachmentCount = 1;
    colorBlending.pAttachments = &colorBlendAttachment;

    VkDynamicState dynamicStates[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamicState{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamicState.dynamicStateCount = 2;
    dynamicState.pDynamicStates = dynamicStates;

    VkPushConstantRange pushConstantRange{};
    pushConstantRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    pushConstantRange.offset = 0;
    pushConstantRange.size = sizeof(ParticlesPushConstants);

    VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layoutInfo.setLayoutCount = 0;
    layoutInfo.pSetLayouts = nullptr;
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges = &pushConstantRange;

    VKR(vkCreatePipelineLayout(state.vkDevice, &layoutInfo, nullptr, &state.particlesPipelineLayout));

    VkPipelineDepthStencilStateCreateInfo depthStencil{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    depthStencil.depthTestEnable = VK_TRUE;
    depthStencil.depthWriteEnable = VK_FALSE;
    depthStencil.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;

    VkGraphicsPipelineCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pipelineInfo.stageCount = 2;
    pipelineInfo.pStages = stages;
    pipelineInfo.pVertexInputState = &vertexInput;
    pipelineInfo.pInputAssemblyState = &inputAssembly;
    pipelineInfo.pViewportState = &viewportState;
    pipelineInfo.pRasterizationState = &rasterizer;
    pipelineInfo.pMultisampleState = &multisampling;
    pipelineInfo.pColorBlendState = &colorBlending;
    pipelineInfo.pDepthStencilState = &depthStencil;
    pipelineInfo.pDynamicState = &dynamicState;
    pipelineInfo.layout = state.particlesPipelineLayout;
    pipelineInfo.renderPass = state.renderPass;
    pipelineInfo.subpass = 0;

    VKR(vkCreateGraphicsPipelines(state.vkDevice, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &state.particlesPipeline));

    vkDestroyShaderModule(state.vkDevice, fragModule, nullptr);
    vkDestroyShaderModule(state.vkDevice, vertModule, nullptr);

    LOGI("Particles: pipeline Vulkan de starfield criado com sucesso (additive, no-discard)");
}

static void DestroyParticlesResources(AppState& state) {
    if (state.particlesPipeline != VK_NULL_HANDLE) {
        vkDestroyPipeline(state.vkDevice, state.particlesPipeline, nullptr);
        state.particlesPipeline = VK_NULL_HANDLE;
    }
    if (state.particlesPipelineLayout != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(state.vkDevice, state.particlesPipelineLayout, nullptr);
        state.particlesPipelineLayout = VK_NULL_HANDLE;
    }
    if (state.particlesVertexBuffer != VK_NULL_HANDLE) {
        vkDestroyBuffer(state.vkDevice, state.particlesVertexBuffer, nullptr);
        state.particlesVertexBuffer = VK_NULL_HANDLE;
    }
    if (state.particlesVertexMemory != VK_NULL_HANDLE) {
        vkFreeMemory(state.vkDevice, state.particlesVertexMemory, nullptr);
        state.particlesVertexMemory = VK_NULL_HANDLE;
    }
    if (state.particlesIndexBuffer != VK_NULL_HANDLE) {
        vkDestroyBuffer(state.vkDevice, state.particlesIndexBuffer, nullptr);
        state.particlesIndexBuffer = VK_NULL_HANDLE;
    }
    if (state.particlesIndexMemory != VK_NULL_HANDLE) {
        vkFreeMemory(state.vkDevice, state.particlesIndexMemory, nullptr);
        state.particlesIndexMemory = VK_NULL_HANDLE;
    }
    state.particlesIndexCount = 0;
    state.particlesLoaded = false;
}

static void GenerateParticlesMesh(AppState& state) {
    if (state.particlesLoaded) return;

    // ~200 delicate stardust billboards in radius 4.2m - 13.0m, excluding the frontal video screen cone.
    const uint32_t kParticleCount = 200;
    std::vector<EnvironmentVertex> vertices;
    std::vector<uint32_t> indices;
    vertices.reserve(kParticleCount * 4);
    indices.reserve(kParticleCount * 6);

    uint32_t seed = 0x12345678;
    auto lcgRand = [&seed]() -> float {
        seed = seed * 1664525u + 1013904223u;
        return static_cast<float>(seed & 0x00FFFFFF) / static_cast<float>(0x01000000);
    };

    uint32_t generated = 0;
    uint32_t attempts = 0;
    while (generated < kParticleCount && attempts < kParticleCount * 6) {
        ++attempts;
        float u = lcgRand() * 2.0f - 1.0f;
        float phi = lcgRand() * 6.2831853f;
        float sinTheta = sqrtf(std::max(0.0f, 1.0f - u * u));
        float radius = 4.2f + lcgRand() * 8.8f;

        XrVector3f center = {
            radius * sinTheta * cosf(phi),
            radius * u + 1.5f,
            radius * sinTheta * sinf(phi)
        };

        // Keep stardust clear of the frontal viewing cone around the virtual screen so particles never
        // distract near the video edges.
        if (center.z < -1.5f) {
            const float invDepth = 1.0f / fabsf(center.z);
            const float hTan = fabsf(center.x) * invDepth;
            const float vTan = fabsf(center.y - 1.8f) * invDepth;
            if (hTan < 0.72f && vTan < 0.44f) {
                continue;
            }
        }

        const XrVector3f toEye = {0.0f - center.x, 1.5f - center.y, 0.0f - center.z};
        const float len = Vec3Length(toEye);
        if (len < 0.001f) continue;
        const XrVector3f fwd = Vec3Scale(toEye, 1.0f / len);

        XrVector3f worldUp = {0.0f, 1.0f, 0.0f};
        if (fabsf(fwd.y) > 0.9f) {
            worldUp = {1.0f, 0.0f, 0.0f};
        }
        XrVector3f right = {
            worldUp.y * fwd.z - worldUp.z * fwd.y,
            worldUp.z * fwd.x - worldUp.x * fwd.z,
            worldUp.x * fwd.y - worldUp.y * fwd.x
        };
        const float rLen = Vec3Length(right);
        if (rLen < 0.001f) continue;
        right = Vec3Scale(right, 1.0f / rLen);

        const XrVector3f up = {
            fwd.y * right.z - fwd.z * right.y,
            fwd.z * right.x - fwd.x * right.z,
            fwd.x * right.y - fwd.y * right.x
        };

        // Distance-scaled subtle stardust (1.2cm to 3.4cm half-size) for consistent angular size.
        const float pSize = (0.011f + lcgRand() * 0.014f) * (0.65f + radius * 0.07f);
        const float rX = right.x * pSize, rY = right.y * pSize, rZ = right.z * pSize;
        const float uX = up.x * pSize, uY = up.y * pSize, uZ = up.z * pSize;

        const float colorTint = lcgRand();
        const float jitter = (lcgRand() - 0.5f) * 0.016f; // Unique per-particle hash for drift/twinkle phase
        XrVector4f pColor = {0.82f + jitter, 0.88f - jitter, 0.96f, 0.55f};
        if (colorTint < 0.40f) {
            pColor = {0.42f + jitter, 0.78f - jitter, 1.0f, 0.62f}; // Cool blue-cyan star
        } else if (colorTint < 0.68f) {
            pColor = {0.98f + jitter, 0.90f - jitter, 0.72f, 0.52f}; // Warm pale gold star
        } else if (colorTint < 0.82f) {
            pColor = {0.72f + jitter, 0.58f - jitter, 1.0f, 0.48f}; // Soft nebula violet speck
        }

        const uint32_t baseIdx = static_cast<uint32_t>(vertices.size());

        EnvironmentVertex v0{};
        v0.pos[0] = center.x - rX - uX;
        v0.pos[1] = center.y - rY - uY;
        v0.pos[2] = center.z - rZ - uZ;
        v0.normal[0] = -1.0f; v0.normal[1] = -1.0f; v0.normal[2] = 0.0f;
        v0.color[0] = pColor.x; v0.color[1] = pColor.y; v0.color[2] = pColor.z; v0.color[3] = pColor.w;
        vertices.push_back(v0);

        EnvironmentVertex v1{};
        v1.pos[0] = center.x + rX - uX;
        v1.pos[1] = center.y + rY - uY;
        v1.pos[2] = center.z + rZ - uZ;
        v1.normal[0] = 1.0f; v1.normal[1] = -1.0f; v1.normal[2] = 0.0f;
        v1.color[0] = pColor.x; v1.color[1] = pColor.y; v1.color[2] = pColor.z; v1.color[3] = pColor.w;
        vertices.push_back(v1);

        EnvironmentVertex v2{};
        v2.pos[0] = center.x + rX + uX;
        v2.pos[1] = center.y + rY + uY;
        v2.pos[2] = center.z + rZ + uZ;
        v2.normal[0] = 1.0f; v2.normal[1] = 1.0f; v2.normal[2] = 0.0f;
        v2.color[0] = pColor.x; v2.color[1] = pColor.y; v2.color[2] = pColor.z; v2.color[3] = pColor.w;
        vertices.push_back(v2);

        EnvironmentVertex v3{};
        v3.pos[0] = center.x - rX + uX;
        v3.pos[1] = center.y - rY + uY;
        v3.pos[2] = center.z - rZ + uZ;
        v3.normal[0] = -1.0f; v3.normal[1] = 1.0f; v3.normal[2] = 0.0f;
        v3.color[0] = pColor.x; v3.color[1] = pColor.y; v3.color[2] = pColor.z; v3.color[3] = pColor.w;
        vertices.push_back(v3);

        indices.push_back(baseIdx + 0);
        indices.push_back(baseIdx + 1);
        indices.push_back(baseIdx + 2);
        indices.push_back(baseIdx + 0);
        indices.push_back(baseIdx + 2);
        indices.push_back(baseIdx + 3);
        ++generated;
    }

    UploadBufferToDeviceLocal(
        state, vertices.data(), vertices.size() * sizeof(EnvironmentVertex),
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, state.particlesVertexBuffer, state.particlesVertexMemory);
    UploadBufferToDeviceLocal(
        state, indices.data(), indices.size() * sizeof(uint32_t),
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT, state.particlesIndexBuffer, state.particlesIndexMemory);

    state.particlesIndexCount = static_cast<uint32_t>(indices.size());
    state.particlesLoaded = true;
    LOGI("Particles: Malha de starfield gerada em DEVICE_LOCAL (%u particulas, %zu vertices, %u indices)",
         generated, vertices.size(), state.particlesIndexCount);
}

static void DrawParticlesIfEnabled(
    AppState& state, VkCommandBuffer cmd, const Mat4& proj, const Mat4& view, XrVector3f headCenter) {
    if (state.passthroughActive || !state.envParticlesEnabled || !state.particlesLoaded ||
        state.particlesPipeline == VK_NULL_HANDLE || state.particlesVertexBuffer == VK_NULL_HANDLE ||
        state.particlesIndexBuffer == VK_NULL_HANDLE) {
        return;
    }

    const Mat4 envModel = vrplayer::ComputeEnvironmentModel(
        state.bedModeEnabled, headCenter, state.sceneTranslationOffset, state.sceneOrientationMatrix,
        state.envSpawnOffset);
    const float brightnessLinear = vrplayer::PerceptualBrightnessToLinear(get_environment_brightness());

    ParticlesPushConstants pc{};
    pc.mvp = Mat4Multiply(Mat4Multiply(proj, view), envModel);
    pc.tintColor = {1.0f, 1.0f, 1.0f, 1.0f};
    pc.glowParams = {
        state.roomScreenGlowIntensity,
        brightnessLinear,
        static_cast<float>(state.predictedDisplayTimeSeconds),
        0.0f
    };
    pc.screenPos = {0.0f, 0.0f, 0.0f, 1.0f};

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, state.particlesPipeline);
    VkDeviceSize pOffset = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &state.particlesVertexBuffer, &pOffset);
    vkCmdBindIndexBuffer(cmd, state.particlesIndexBuffer, 0, VK_INDEX_TYPE_UINT32);
    vkCmdPushConstants(
        cmd, state.particlesPipelineLayout,
        VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
        0, sizeof(pc), &pc);
    vkCmdDrawIndexed(cmd, state.particlesIndexCount, 1, 0, 0, 0);
    CountDrawCallIndexed(state.particlesIndexCount);
}

// Transição Suave de Ambientes Virtuais (Fase 0.5 §3 T3.5 / #53)
static void CreateEnvironmentFadePipeline(AppState& state) {
    VkShaderModule vertModule = CreateShaderModule(state, kQuadVertSpirv, kQuadVertSpirv_size);
    VkShaderModule fragModule = CreateShaderModule(state, kQuadFragSpirv, kQuadFragSpirv_size);

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertModule;
    stages[0].pName = "main";
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragModule;
    stages[1].pName = "main";

    VkVertexInputBindingDescription bindingDesc{};
    bindingDesc.binding = 0;
    bindingDesc.stride = 3 * sizeof(float);
    bindingDesc.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

    VkVertexInputAttributeDescription attrDesc{};
    attrDesc.location = 0;
    attrDesc.binding = 0;
    attrDesc.format = VK_FORMAT_R32G32B32_SFLOAT;
    attrDesc.offset = 0;

    VkPipelineVertexInputStateCreateInfo vertexInput{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vertexInput.vertexBindingDescriptionCount = 1;
    vertexInput.pVertexBindingDescriptions = &bindingDesc;
    vertexInput.vertexAttributeDescriptionCount = 1;
    vertexInput.pVertexAttributeDescriptions = &attrDesc;

    VkPipelineInputAssemblyStateCreateInfo inputAssembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;

    VkPipelineViewportStateCreateInfo viewportState{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewportState.viewportCount = 1;
    viewportState.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo rasterizer{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rasterizer.polygonMode = VK_POLYGON_MODE_FILL;
    rasterizer.cullMode = VK_CULL_MODE_NONE;
    rasterizer.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rasterizer.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo multisampling{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisampling.rasterizationSamples = state.msaaSamples;

    VkPipelineColorBlendAttachmentState colorBlendAttachment{};
    colorBlendAttachment.blendEnable = VK_TRUE;
    colorBlendAttachment.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    colorBlendAttachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    colorBlendAttachment.colorBlendOp = VK_BLEND_OP_ADD;
    colorBlendAttachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    colorBlendAttachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    colorBlendAttachment.alphaBlendOp = VK_BLEND_OP_ADD;
    colorBlendAttachment.colorWriteMask =
        VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
        VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

    VkPipelineColorBlendStateCreateInfo colorBlending{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    colorBlending.attachmentCount = 1;
    colorBlending.pAttachments = &colorBlendAttachment;

    VkDynamicState dynamicStates[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamicState{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamicState.dynamicStateCount = 2;
    dynamicState.pDynamicStates = dynamicStates;

    VkPipelineDepthStencilStateCreateInfo depthStencil{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    depthStencil.depthTestEnable = VK_FALSE;
    depthStencil.depthWriteEnable = VK_FALSE;

    VkGraphicsPipelineCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pipelineInfo.stageCount = 2;
    pipelineInfo.pStages = stages;
    pipelineInfo.pVertexInputState = &vertexInput;
    pipelineInfo.pInputAssemblyState = &inputAssembly;
    pipelineInfo.pViewportState = &viewportState;
    pipelineInfo.pRasterizationState = &rasterizer;
    pipelineInfo.pMultisampleState = &multisampling;
    pipelineInfo.pColorBlendState = &colorBlending;
    pipelineInfo.pDepthStencilState = &depthStencil;
    pipelineInfo.pDynamicState = &dynamicState;
    pipelineInfo.layout = state.pipelineLayout;
    pipelineInfo.renderPass = state.renderPass;
    pipelineInfo.subpass = 0;

    VKR(vkCreateGraphicsPipelines(state.vkDevice, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &state.envFadePipeline));

    vkDestroyShaderModule(state.vkDevice, fragModule, nullptr);
    vkDestroyShaderModule(state.vkDevice, vertModule, nullptr);

    LOGI("Ambiente: pipeline Vulkan de transicao fade criado com sucesso");
}

static void DrawEnvironmentFade(AppState& state, VkCommandBuffer cmd) {
    if (state.envTransitionAlpha <= 0.001f || state.envFadePipeline == VK_NULL_HANDLE ||
        state.quadVertexBuffer == VK_NULL_HANDLE) {
        return;
    }
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, state.envFadePipeline);
    VkDeviceSize offset = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &state.quadVertexBuffer, &offset);

    QuadPushConstants pc{};
    pc.mvp = Mat4Scale(2.0f, 2.0f, 1.0f);
    pc.color[0] = 0.0f;
    pc.color[1] = 0.0f;
    pc.color[2] = 0.0f;
    pc.color[3] = state.envTransitionAlpha;

    vkCmdPushConstants(cmd, state.pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(pc), &pc);
    vkCmdDraw(cmd, 4, 1, 0, 0);
    CountDrawCall(4);
}

// Carregamento de dados de CPU assíncrono (Fase 0.5 §3 T3.5 / #53)
constexpr size_t kMaxEnvironmentTextures = 16;
constexpr size_t kMaxEnvironmentMaterials = 32;

// Computes cofactor matrix (det * M^-T) of the upper-left 3x3 of a column-major 4x4 matrix,
// plus its determinant so negative-scale mirrored nodes flip triangle winding cleanly.
static float ComputeNormalMatrix3x3(const cgltf_float m[16], float outN[9]) {
    const float a00 = m[0], a01 = m[4], a02 = m[8];
    const float a10 = m[1], a11 = m[5], a12 = m[9];
    const float a20 = m[2], a21 = m[6], a22 = m[10];

    const float c00 =  (a11 * a22 - a12 * a21);
    const float c01 = -(a10 * a22 - a12 * a20);
    const float c02 =  (a10 * a21 - a11 * a20);

    const float c10 = -(a01 * a22 - a02 * a21);
    const float c11 =  (a00 * a22 - a02 * a20);
    const float c12 = -(a00 * a21 - a01 * a20);

    const float c20 =  (a01 * a12 - a02 * a11);
    const float c21 = -(a00 * a12 - a02 * a10);
    const float c22 =  (a00 * a11 - a01 * a10);

    // Column-major 3x3 storing cofactor matrix (inverse-transpose up to positive scale).
    const float det = a00 * c00 + a01 * c01 + a02 * c02;
    const float sign = (det < 0.0f) ? -1.0f : 1.0f;
    outN[0] = c00 * sign; outN[3] = c01 * sign; outN[6] = c02 * sign;
    outN[1] = c10 * sign; outN[4] = c11 * sign; outN[7] = c12 * sign;
    outN[2] = c20 * sign; outN[5] = c21 * sign; outN[8] = c22 * sign;
    return det;
}

static int32_t ResolveGltfImageIndex(const cgltf_data* data, const cgltf_texture_view& view, size_t maxTextures) {
    if (!view.texture || !view.texture->image) return -1;
    const size_t idx = static_cast<size_t>(view.texture->image - data->images);
    return (idx < maxTextures) ? static_cast<int32_t>(idx) : -1;
}

static CpuEnvironmentData LoadEnvironmentCpuData(AAssetManager* assetManager, const std::string& envId, bool astcSupported) {
    CpuEnvironmentData data;
    data.envId = envId;

    if (envId == "void" || envId.empty() || !assetManager) {
        return data;
    }

    std::string configPath = "environments/" + envId + "/config.ini";
    AAsset* cfgAsset = AAssetManager_open(assetManager, configPath.c_str(), AASSET_MODE_BUFFER);
    if (cfgAsset) {
        size_t cfgSize = static_cast<size_t>(AAsset_getLength(cfgAsset));
        const char* cfgBuffer = static_cast<const char*>(AAsset_getBuffer(cfgAsset));
        if (cfgBuffer && cfgSize > 0) {
            std::string iniContent(cfgBuffer, cfgSize);
            data.config = EnvironmentConfig::Parse(iniContent);
            data.hasConfig = true;
        }
        AAsset_close(cfgAsset);
    } else {
        const std::string customConfigPath = CustomEnvironmentConfigPath(envId);
        std::ifstream customConfig;
        if (!customConfigPath.empty()) customConfig.open(customConfigPath);
        if (customConfig) {
            std::stringstream buffer;
            buffer << customConfig.rdbuf();
            data.config = EnvironmentConfig::Parse(buffer.str());
            data.hasConfig = true;
        }
    }

    // Skybox
    if (!data.config.skyboxFile.empty()) {
        std::string skyboxPath = data.config.skyboxFile;
        if (skyboxPath.rfind("environments/", 0) != 0) {
            skyboxPath = "environments/" + skyboxPath;
        }
        AAsset* asset = AAssetManager_open(assetManager, skyboxPath.c_str(), AASSET_MODE_BUFFER);
        if (asset) {
            size_t assetSize = static_cast<size_t>(AAsset_getLength(asset));
            const void* assetBuffer = AAsset_getBuffer(asset);
            if (assetBuffer && assetSize > 0) {
                int width = 0, height = 0, channels = 0;
                stbi_uc* pixels = stbi_load_from_memory(
                    reinterpret_cast<const stbi_uc*>(assetBuffer),
                    static_cast<int>(assetSize),
                    &width, &height, &channels, 4);
                if (pixels && width > 0 && height > 0) {
                    size_t sz = static_cast<size_t>(width) * static_cast<size_t>(height) * 4;
                    data.skyboxPixels.assign(pixels, pixels + sz);
                    data.skyboxWidth = width;
                    data.skyboxHeight = height;
                    data.hasSkybox = true;
                    stbi_image_free(pixels);
                }
            }
            AAsset_close(asset);
        }
    }

    // 3D Model GLB
    std::string modelTarget = data.config.modelFile.empty() ? ("environments/" + envId + "/model.glb") : data.config.modelFile;
    cgltf_options options{};
    cgltf_data* gltfData = nullptr;
    // cgltf keeps pointers into the GLB's binary chunk, so the asset must outlive every accessor read.
    AAsset* modelAsset = nullptr;
    bool isFilePath = (!modelTarget.empty() && modelTarget[0] == '/');

    if (isFilePath) {
        cgltf_result res = cgltf_parse_file(&options, modelTarget.c_str(), &gltfData);
        if (res == cgltf_result_success && gltfData) {
            res = cgltf_load_buffers(&options, gltfData, modelTarget.c_str());
            if (res != cgltf_result_success) {
                cgltf_free(gltfData);
                gltfData = nullptr;
            }
        } else {
            LOGE("Ambiente: Falha ao carregar modelo GLB do arquivo '%s'", modelTarget.c_str());
            gltfData = nullptr;
        }
    } else {
        std::string assetPath = modelTarget;
        if (assetPath.rfind("environments/", 0) != 0) {
            assetPath = "environments/" + assetPath;
        }
        modelAsset = AAssetManager_open(assetManager, assetPath.c_str(), AASSET_MODE_BUFFER);
        if (modelAsset) {
            size_t assetSize = static_cast<size_t>(AAsset_getLength(modelAsset));
            const void* assetBuffer = AAsset_getBuffer(modelAsset);
            if (assetBuffer && assetSize > 0) {
                cgltf_result res = cgltf_parse(&options, assetBuffer, assetSize, &gltfData);
                if (res == cgltf_result_success && gltfData) {
                    res = cgltf_load_buffers(&options, gltfData, nullptr);
                    if (res != cgltf_result_success) {
                        cgltf_free(gltfData);
                        gltfData = nullptr;
                    }
                }
            }
        }
    }

    if (gltfData) {
        EnvironmentValidationReport valReport;
        EnvironmentValidationResult valRes = ValidateEnvironment(gltfData, &valReport);
        if (valRes != EnvironmentValidationResult::Ok) {
            LOGE("Ambiente: Validacao do modelo '%s' falhou: %s (triangles=%zu, maxTex=%dx%d)",
                 modelTarget.c_str(), valReport.messageKey, valReport.totalTriangles,
                 valReport.maxTextureWidth, valReport.maxTextureHeight);
            cgltf_free(gltfData);
            gltfData = nullptr;
        }
    }

    if (gltfData) {
        const size_t textureCount = std::min(gltfData->images_count, kMaxEnvironmentTextures);
        data.textures.resize(textureCount);
        for (size_t i = 0; i < textureCount; ++i) {
            const cgltf_image& img = gltfData->images[i];
            CpuEnvironmentTexture& tex = data.textures[i];
            tex.srgb = IsEnvironmentImageSrgb(gltfData, &img);

            if (isFilePath && astcSupported) {
                std::ifstream cacheFile(modelTarget + "." + std::to_string(i) + ".astc", std::ios::binary);
                const std::vector<uint8_t> cacheBytes((std::istreambuf_iterator<char>(cacheFile)), std::istreambuf_iterator<char>());
                AstcImage cached;
                if (ParseAstcCache(cacheBytes.data(), cacheBytes.size(), &cached) && cached.srgb == tex.srgb) {
                    tex.width = cached.width;
                    tex.height = cached.height;
                    tex.astc = true;
                    tex.bytes = std::move(cached.blocks);
                    continue;
                }
            }

            if (!img.buffer_view) continue;
            int w = 0, h = 0, channels = 0;
            stbi_uc* pixels = stbi_load_from_memory(
                reinterpret_cast<const stbi_uc*>(cgltf_buffer_view_data(img.buffer_view)),
                static_cast<int>(img.buffer_view->size), &w, &h, &channels, 4);
            if (!pixels) continue;
            tex.width = static_cast<uint32_t>(w);
            tex.height = static_cast<uint32_t>(h);
            tex.bytes.assign(pixels, pixels + static_cast<size_t>(w) * static_cast<size_t>(h) * 4);
            stbi_image_free(pixels);
        }

        // Material 0 is always the default fallback material for primitives without a glTF material.
        data.materials.clear();
        data.materials.push_back(EnvironmentMaterial{});
        const size_t matLimit = std::min(gltfData->materials_count, kMaxEnvironmentMaterials - 1);
        for (size_t mi = 0; mi < matLimit; ++mi) {
            const cgltf_material& gm = gltfData->materials[mi];
            EnvironmentMaterial mat{};
            if (gm.has_pbr_metallic_roughness) {
                for (int c = 0; c < 4; ++c) {
                    mat.baseColorFactor[c] = gm.pbr_metallic_roughness.base_color_factor[c];
                }
                mat.metallicFactor = gm.pbr_metallic_roughness.metallic_factor;
                mat.roughnessFactor = gm.pbr_metallic_roughness.roughness_factor;
                const int32_t baseIdx = ResolveGltfImageIndex(
                    gltfData, gm.pbr_metallic_roughness.base_color_texture, textureCount);
                if (baseIdx >= 0 && !data.textures[static_cast<size_t>(baseIdx)].bytes.empty()) {
                    mat.baseColorTexture = baseIdx;
                }
            }

            const int32_t mrIdx = gm.has_pbr_metallic_roughness
                ? ResolveGltfImageIndex(gltfData, gm.pbr_metallic_roughness.metallic_roughness_texture, textureCount)
                : -1;
            const int32_t occIdx = ResolveGltfImageIndex(gltfData, gm.occlusion_texture, textureCount);
            mat.occlusionStrength = (occIdx >= 0) ? gm.occlusion_texture.scale : 0.0f;

            if (mrIdx >= 0 && !data.textures[static_cast<size_t>(mrIdx)].bytes.empty()) {
                if (occIdx == mrIdx) {
                    // Shared packed ORM image (R=AO, G=Roughness, B=Metallic).
                    mat.ormTexture = mrIdx;
                } else if (occIdx >= 0 && !data.textures[static_cast<size_t>(occIdx)].bytes.empty() &&
                           !data.textures[static_cast<size_t>(mrIdx)].astc &&
                           !data.textures[static_cast<size_t>(occIdx)].astc &&
                           data.textures[static_cast<size_t>(mrIdx)].width == data.textures[static_cast<size_t>(occIdx)].width &&
                           data.textures[static_cast<size_t>(mrIdx)].height == data.textures[static_cast<size_t>(occIdx)].height &&
                           data.textures.size() < kMaxEnvironmentTextures) {
                    // Merge separate AO + MetallicRoughness maps into a single linear ORM texture.
                    CpuEnvironmentTexture merged = data.textures[static_cast<size_t>(mrIdx)];
                    const auto& occBytes = data.textures[static_cast<size_t>(occIdx)].bytes;
                    for (size_t p = 0; p + 3 < merged.bytes.size(); p += 4) {
                        merged.bytes[p] = occBytes[p];
                    }
                    merged.srgb = false;
                    mat.ormTexture = static_cast<int32_t>(data.textures.size());
                    data.textures.push_back(std::move(merged));
                } else {
                    mat.ormTexture = mrIdx;
                    if (occIdx < 0) mat.occlusionStrength = 0.0f;
                }
            } else if (occIdx >= 0 && !data.textures[static_cast<size_t>(occIdx)].bytes.empty()) {
                // Occlusion-only texture: keep R channel and force G=255, B=255 so roughness/metallic factors pass through.
                if (!data.textures[static_cast<size_t>(occIdx)].astc && data.textures.size() < kMaxEnvironmentTextures) {
                    CpuEnvironmentTexture occPacked = data.textures[static_cast<size_t>(occIdx)];
                    for (size_t p = 0; p + 3 < occPacked.bytes.size(); p += 4) {
                        occPacked.bytes[p + 1] = 255;
                        occPacked.bytes[p + 2] = 255;
                        occPacked.bytes[p + 3] = 255;
                    }
                    occPacked.srgb = false;
                    mat.ormTexture = static_cast<int32_t>(data.textures.size());
                    data.textures.push_back(std::move(occPacked));
                }
            }

            const float emissiveStrength = gm.has_emissive_strength ? gm.emissive_strength.emissive_strength : 1.0f;
            for (int c = 0; c < 3; ++c) {
                mat.emissiveFactor[c] = gm.emissive_factor[c] * emissiveStrength;
            }
            const int32_t emIdx = ResolveGltfImageIndex(gltfData, gm.emissive_texture, textureCount);
            if (emIdx >= 0 && !data.textures[static_cast<size_t>(emIdx)].bytes.empty()) {
                mat.emissiveTexture = emIdx;
            }

            mat.unlit = (gm.unlit != 0);
            mat.doubleSided = (gm.double_sided != 0);
            data.materials.push_back(mat);
        }

        // Bucket triangle indices by material so multi-node glTF scenes batch into at most 1 draw call per material.
        std::vector<std::vector<uint32_t>> indicesByMaterial(data.materials.size());

        auto appendMesh = [&](const cgltf_mesh& mesh, const cgltf_float worldMat[16]) {
            float normMat[9];
            const float det = ComputeNormalMatrix3x3(worldMat, normMat);
            const bool flipWinding = (det < 0.0f);

            for (size_t p = 0; p < mesh.primitives_count; ++p) {
                const auto& prim = mesh.primitives[p];
                if (prim.type != cgltf_primitive_type_triangles) continue;

                uint32_t vertexBase = static_cast<uint32_t>(data.vertices.size());
                cgltf_accessor* posAcc = nullptr;
                cgltf_accessor* normAcc = nullptr;
                cgltf_accessor* colorAcc = nullptr;
                cgltf_accessor* uvAcc = nullptr;

                for (size_t a = 0; a < prim.attributes_count; ++a) {
                    if (prim.attributes[a].type == cgltf_attribute_type_position) posAcc = prim.attributes[a].data;
                    else if (prim.attributes[a].type == cgltf_attribute_type_normal) normAcc = prim.attributes[a].data;
                    else if (prim.attributes[a].type == cgltf_attribute_type_color) colorAcc = prim.attributes[a].data;
                    else if (prim.attributes[a].type == cgltf_attribute_type_texcoord && prim.attributes[a].index == 0) uvAcc = prim.attributes[a].data;
                }

                if (!posAcc) continue;

                size_t count = posAcc->count;
                for (size_t i = 0; i < count; ++i) {
                    EnvironmentVertex v{};
                    float lp[3] = {0.0f, 0.0f, 0.0f};
                    float ln[3] = {0.0f, 1.0f, 0.0f};
                    v.color[0] = v.color[1] = v.color[2] = v.color[3] = 1.0f;

                    cgltf_accessor_read_float(posAcc, i, lp, 3);
                    v.pos[0] = worldMat[0] * lp[0] + worldMat[4] * lp[1] + worldMat[8] * lp[2] + worldMat[12];
                    v.pos[1] = worldMat[1] * lp[0] + worldMat[5] * lp[1] + worldMat[9] * lp[2] + worldMat[13];
                    v.pos[2] = worldMat[2] * lp[0] + worldMat[6] * lp[1] + worldMat[10] * lp[2] + worldMat[14];

                    if (uvAcc) cgltf_accessor_read_float(uvAcc, i, v.uv, 2);
                    if (normAcc) cgltf_accessor_read_float(normAcc, i, ln, 3);
                    float wn[3] = {
                        normMat[0] * ln[0] + normMat[3] * ln[1] + normMat[6] * ln[2],
                        normMat[1] * ln[0] + normMat[4] * ln[1] + normMat[7] * ln[2],
                        normMat[2] * ln[0] + normMat[5] * ln[1] + normMat[8] * ln[2],
                    };
                    const float nLen = sqrtf(wn[0] * wn[0] + wn[1] * wn[1] + wn[2] * wn[2]);
                    if (nLen > 1e-6f) {
                        v.normal[0] = wn[0] / nLen;
                        v.normal[1] = wn[1] / nLen;
                        v.normal[2] = wn[2] / nLen;
                    } else {
                        v.normal[0] = 0.0f; v.normal[1] = 1.0f; v.normal[2] = 0.0f;
                    }

                    if (colorAcc) {
                        float c[4] = {1.0f, 1.0f, 1.0f, 1.0f};
                        cgltf_accessor_read_float(colorAcc, i, c, colorAcc->type == cgltf_type_vec4 ? 4 : 3);
                        v.color[0] = c[0]; v.color[1] = c[1]; v.color[2] = c[2]; v.color[3] = c[3];
                    }
                    data.vertices.push_back(v);
                }

                int32_t matIndex = 0;
                if (prim.material) {
                    const size_t gmIdx = static_cast<size_t>(prim.material - gltfData->materials);
                    if (gmIdx + 1 < data.materials.size()) {
                        matIndex = static_cast<int32_t>(gmIdx + 1);
                    }
                }
                auto& bucket = indicesByMaterial[static_cast<size_t>(matIndex)];

                auto pushTri = [&](uint32_t i0, uint32_t i1, uint32_t i2) {
                    bucket.push_back(vertexBase + i0);
                    if (flipWinding) {
                        bucket.push_back(vertexBase + i2);
                        bucket.push_back(vertexBase + i1);
                    } else {
                        bucket.push_back(vertexBase + i1);
                        bucket.push_back(vertexBase + i2);
                    }
                };

                if (prim.indices) {
                    const size_t icount = prim.indices->count;
                    for (size_t i = 0; i + 2 < icount; i += 3) {
                        pushTri(static_cast<uint32_t>(cgltf_accessor_read_index(prim.indices, i)),
                                static_cast<uint32_t>(cgltf_accessor_read_index(prim.indices, i + 1)),
                                static_cast<uint32_t>(cgltf_accessor_read_index(prim.indices, i + 2)));
                    }
                } else {
                    for (size_t i = 0; i + 2 < count; i += 3) {
                        pushTri(static_cast<uint32_t>(i), static_cast<uint32_t>(i + 1), static_cast<uint32_t>(i + 2));
                    }
                }
            }
        };

        // Traverse scene node hierarchy with full world transforms; fall back to raw meshes if no nodes reference meshes.
        bool anyMeshNode = false;
        for (size_t n = 0; n < gltfData->nodes_count; ++n) {
            const cgltf_node& node = gltfData->nodes[n];
            if (!node.mesh) continue;
            anyMeshNode = true;
            cgltf_float worldMat[16];
            cgltf_node_transform_world(&node, worldMat);
            appendMesh(*node.mesh, worldMat);
        }
        if (!anyMeshNode) {
            const cgltf_float identity[16] = {
                1, 0, 0, 0,
                0, 1, 0, 0,
                0, 0, 1, 0,
                0, 0, 0, 1
            };
            for (size_t m = 0; m < gltfData->meshes_count; ++m) {
                appendMesh(gltfData->meshes[m], identity);
            }
        }

        // Emit single-sided materials first, then double-sided, minimizing pipeline switches.
        for (int pass = 0; pass < 2; ++pass) {
            const bool wantDoubleSided = (pass == 1);
            for (size_t mi = 0; mi < data.materials.size(); ++mi) {
                if (data.materials[mi].doubleSided != wantDoubleSided) continue;
                const auto& bucket = indicesByMaterial[mi];
                if (bucket.empty()) continue;
                const uint32_t firstIndex = static_cast<uint32_t>(data.indices.size());
                data.indices.insert(data.indices.end(), bucket.begin(), bucket.end());
                data.drawRanges.push_back({firstIndex, static_cast<uint32_t>(bucket.size()), static_cast<int32_t>(mi)});
            }
        }

        if (!data.vertices.empty() && !data.indices.empty()) {
            data.hasMesh = true;
        }
        cgltf_free(gltfData);
    }
    if (modelAsset) AAsset_close(modelAsset);

    return data;
}

static void DestroyEnvironmentTextures(AppState& state) {
    for (EnvironmentTexture& tex : state.envTextures) {
        if (tex.view != VK_NULL_HANDLE) vkDestroyImageView(state.vkDevice, tex.view, nullptr);
        if (tex.image != VK_NULL_HANDLE) vkDestroyImage(state.vkDevice, tex.image, nullptr);
        if (tex.memory != VK_NULL_HANDLE) vkFreeMemory(state.vkDevice, tex.memory, nullptr);
    }
    state.envTextures.clear();
    state.envMaterials.clear();
    state.envDrawRanges.clear();
    if (state.envTexturePool != VK_NULL_HANDLE) {
        vkResetDescriptorPool(state.vkDevice, state.envTexturePool, 0);
    }
}

static void AddEnvironmentTexture(AppState& state, uint32_t width, uint32_t height, VkFormat format,
                                  const uint8_t* bytes, VkDeviceSize sizeBytes) {
    const bool isAstc = (format == VK_FORMAT_ASTC_6x6_SRGB_BLOCK || format == VK_FORMAT_ASTC_6x6_UNORM_BLOCK);
    const uint32_t mipLevels = (!isAstc && FormatSupportsLinearBlitMipmaps(state, format))
                                   ? ComputeEnvironmentTextureMipLevels(width, height, false)
                                   : 1;

    EnvironmentTexture tex;
    CreateUiImage(state, width, height, tex.image, tex.memory, tex.view, format, mipLevels);
    UpdateUiImageFromBytes(state, bytes, width, height, tex.image, sizeBytes, mipLevels);
    state.envTextures.push_back(tex);
}

// envTextures[0] is the 1x1 white fallback, so texture index N lives at envTextures[N + 1].
static void UploadEnvironmentTextures(AppState& state, const CpuEnvironmentData& data) {
    CreateEnvironmentTextureLayout(state);
    if (state.envTexturePool == VK_NULL_HANDLE) {
        VkDescriptorPoolSize poolSize{
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            static_cast<uint32_t>(kMaxEnvironmentMaterials * 3)};
        VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        poolInfo.maxSets = static_cast<uint32_t>(kMaxEnvironmentMaterials);
        poolInfo.poolSizeCount = 1;
        poolInfo.pPoolSizes = &poolSize;
        VKR(vkCreateDescriptorPool(state.vkDevice, &poolInfo, nullptr, &state.envTexturePool));
    }

    const uint8_t white[4] = {255, 255, 255, 255};
    AddEnvironmentTexture(state, 1, 1, VK_FORMAT_R8G8B8A8_UNORM, white, sizeof(white));
    for (const CpuEnvironmentTexture& tex : data.textures) {
        if (tex.bytes.empty()) {
            state.envTextures.push_back({});
            continue;
        }
        VkFormat format = tex.srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
        if (tex.astc) format = tex.srgb ? VK_FORMAT_ASTC_6x6_SRGB_BLOCK : VK_FORMAT_ASTC_6x6_UNORM_BLOCK;
        AddEnvironmentTexture(state, tex.width, tex.height, format, tex.bytes.data(), tex.bytes.size());
        LOGI("Ambiente: textura %zu carregada (%ux%u, %s, %s)", state.envTextures.size() - 2, tex.width, tex.height,
             tex.astc ? "ASTC 6x6" : "RGBA8", tex.srgb ? "sRGB" : "linear");
    }

    auto resolveView = [&](int32_t texIdx) -> VkImageView {
        if (texIdx >= 0) {
            const size_t slot = static_cast<size_t>(texIdx + 1);
            if (slot < state.envTextures.size() && state.envTextures[slot].view != VK_NULL_HANDLE) {
                return state.envTextures[slot].view;
            }
        }
        return state.envTextures[0].view;
    };

    state.envMaterials = data.materials;
    if (state.envMaterials.empty()) {
        state.envMaterials.push_back(EnvironmentMaterial{});
    }
    for (EnvironmentMaterial& mat : state.envMaterials) {
        VkDescriptorSetAllocateInfo alloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        alloc.descriptorPool = state.envTexturePool;
        alloc.descriptorSetCount = 1;
        alloc.pSetLayouts = &state.envTextureSetLayout;
        VKR(vkAllocateDescriptorSets(state.vkDevice, &alloc, &mat.set));

        VkDescriptorImageInfo infos[3]{};
        infos[0].imageView = resolveView(mat.baseColorTexture);
        infos[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        infos[1].imageView = resolveView(mat.ormTexture);
        infos[1].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        infos[2].imageView = resolveView(mat.emissiveTexture);
        infos[2].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        VkWriteDescriptorSet writes[3]{};
        for (uint32_t b = 0; b < 3; ++b) {
            writes[b].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[b].dstSet = mat.set;
            writes[b].dstBinding = b;
            writes[b].descriptorCount = 1;
            writes[b].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[b].pImageInfo = &infos[b];
        }
        vkUpdateDescriptorSets(state.vkDevice, 3, writes, 0, nullptr);
    }

    state.envDrawRanges = data.drawRanges;
}

static void ApplyLoadedEnvironment(AppState& state, const CpuEnvironmentData& data) {
    DestroyEnvironmentTextures(state);
    if (state.envVertexBuffer != VK_NULL_HANDLE) {
        vkDestroyBuffer(state.vkDevice, state.envVertexBuffer, nullptr);
        state.envVertexBuffer = VK_NULL_HANDLE;
    }
    if (state.envVertexMemory != VK_NULL_HANDLE) {
        vkFreeMemory(state.vkDevice, state.envVertexMemory, nullptr);
        state.envVertexMemory = VK_NULL_HANDLE;
    }
    if (state.envIndexBuffer != VK_NULL_HANDLE) {
        vkDestroyBuffer(state.vkDevice, state.envIndexBuffer, nullptr);
        state.envIndexBuffer = VK_NULL_HANDLE;
    }
    if (state.envIndexMemory != VK_NULL_HANDLE) {
        vkFreeMemory(state.vkDevice, state.envIndexMemory, nullptr);
        state.envIndexMemory = VK_NULL_HANDLE;
    }
    state.envIndexCount = 0;
    state.envMeshLoaded = false;
    DestroyEnvironmentSkybox(state);
    state.currentEnvironmentId = data.envId;

    if (data.envId == "void" || data.envId.empty()) {
        state.screenPosition = {0.0f, 1.5f, -2.4f};
        state.baseScaleX = 2.8f;
        state.baseScaleY = 1.575f;
        state.defaultScreenPosition = state.screenPosition;
        state.userCustomScreenScale = false;
        state.lastAspectVideoWidth = 0;
        state.lastAspectVideoHeight = 0;
        const auto fit = vrplayer::ComputeFitBounds(VideoContentAspect(state), state.baseScaleX, state.baseScaleY);
        state.screenScaleX = fit.x;
        state.screenScaleY = fit.y;
        state.defaultScreenScaleX = fit.x;
        state.defaultScreenScaleY = fit.y;
        state.envSpawnOffset = {0.0f, 0.0f, 0.0f};
        state.envParticlesEnabled = false;
        LOGI("Environment: Void mode applied successfully (scale=%.2f,%.2f)", state.screenScaleX, state.screenScaleY);
        return;
    }

    if (data.hasConfig) {
        state.screenPosition.x = data.config.screenPosX;
        state.screenPosition.y = data.config.screenPosY;
        state.screenPosition.z = data.config.screenPosZ;
        state.baseScaleX = data.config.screenScaleX;
        state.baseScaleY = data.config.screenScaleY;
        state.defaultScreenPosition = state.screenPosition;
        state.userCustomScreenScale = false;
        state.lastAspectVideoWidth = 0;
        state.lastAspectVideoHeight = 0;
        const auto fit = vrplayer::ComputeFitBounds(VideoContentAspect(state), state.baseScaleX, state.baseScaleY);
        state.screenScaleX = fit.x;
        state.screenScaleY = fit.y;
        state.defaultScreenScaleX = fit.x;
        state.defaultScreenScaleY = fit.y;
        state.envSpawnOffset = {data.config.spawnPosX, data.config.spawnPosY, data.config.spawnPosZ};
        state.envParticlesEnabled = data.config.particlesEnabled;
        if (state.envParticlesEnabled && !state.particlesLoaded) {
            GenerateParticlesMesh(state);
        }
        LOGI("Ambiente: '%s' config aplicado (pos=%.2f,%.2f,%.2f, scale=%.2f,%.2f, spawn=%.2f,%.2f,%.2f, particles=%d)",
             data.envId.c_str(), state.screenPosition.x, state.screenPosition.y, state.screenPosition.z,
             state.screenScaleX, state.screenScaleY, state.envSpawnOffset.x, state.envSpawnOffset.y, state.envSpawnOffset.z,
             state.envParticlesEnabled ? 1 : 0);
    }

    if (data.hasSkybox && !data.skyboxPixels.empty() && data.skyboxWidth > 0 && data.skyboxHeight > 0) {
        UploadSkyboxFromPixels(state, data.skyboxPixels.data(),
                               static_cast<uint32_t>(data.skyboxWidth),
                               static_cast<uint32_t>(data.skyboxHeight));
        LOGI("Skybox: '%s' carregado em sRGB + mipmaps (%dx%d)", data.envId.c_str(), data.skyboxWidth, data.skyboxHeight);
    }

    if (data.hasMesh && !data.vertices.empty() && !data.indices.empty()) {
        const VkDeviceSize vbSize = data.vertices.size() * sizeof(EnvironmentVertex);
        const VkDeviceSize ibSize = data.indices.size() * sizeof(uint32_t);
        UploadBufferToDeviceLocal(
            state, data.vertices.data(), vbSize, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
            state.envVertexBuffer, state.envVertexMemory);
        UploadBufferToDeviceLocal(
            state, data.indices.data(), ibSize, VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
            state.envIndexBuffer, state.envIndexMemory);

        state.envIndexCount = static_cast<uint32_t>(data.indices.size());
        UploadEnvironmentTextures(state, data);
        state.envMeshLoaded = true;
        LOGI("Ambiente: '%s' malha PBR carregada em DEVICE_LOCAL (%zu vertices, %u indices, %zu materiais, %zu draw calls)",
             data.envId.c_str(), data.vertices.size(), state.envIndexCount,
             state.envMaterials.size(), state.envDrawRanges.size());
    }
}

static bool LoadEnvironmentMesh(AppState& state, const std::string& envId) {
    AAssetManager* assetMgr = (state.app && state.app->activity) ? state.app->activity->assetManager : nullptr;
    CpuEnvironmentData data = LoadEnvironmentCpuData(assetMgr, envId, state.supportsAstc);
    ApplyLoadedEnvironment(state, data);
    return true;
}

static void DrawEnvironmentIfLoaded(
    AppState& state, VkCommandBuffer cmd, const Mat4& proj, const Mat4& view,
    XrVector3f headCenter, XrVector3f eyePosWorld, int eye) {
    if (state.passthroughActive || !state.envMeshLoaded || state.envPipeline == VK_NULL_HANDLE ||
        state.envVertexBuffer == VK_NULL_HANDLE || state.envIndexBuffer == VK_NULL_HANDLE ||
        state.envSceneUboMapped == nullptr) {
        return;
    }

    const Mat4 envModel = vrplayer::ComputeEnvironmentModel(
        state.bedModeEnabled, headCenter, state.sceneTranslationOffset, state.sceneOrientationMatrix,
        state.envSpawnOffset);
    const Mat4 mvp = Mat4Multiply(Mat4Multiply(proj, view), envModel);

    const float rawBrightness = get_environment_brightness();
    const float brightnessLinear = vrplayer::PerceptualBrightnessToLinear(rawBrightness);
    const float emissiveScale = vrplayer::ComputeEmissiveScale(rawBrightness);
    const SceneTransforms scene = ComputeSceneTransforms(state, headCenter);
    const auto screenLocal = vrplayer::ComputeScreenInEnvironmentSpace(
        envModel, scene.screenModelNoScale, state.screenScaleX, state.screenScaleY, eyePosWorld);
    const auto preset = vrplayer::GetRoomLightingPreset(state.currentEnvironmentId);

    EnvironmentSceneUbo ubo{};
    ubo.cameraPosLocal = {
        screenLocal.cameraPosLocal.x, screenLocal.cameraPosLocal.y, screenLocal.cameraPosLocal.z,
        static_cast<float>(state.predictedDisplayTimeSeconds)};
    ubo.screenCenterLocal = {
        screenLocal.centerLocal.x, screenLocal.centerLocal.y, screenLocal.centerLocal.z,
        state.roomScreenGlowIntensity};
    ubo.screenRightLocal = {
        screenLocal.halfRightLocal.x, screenLocal.halfRightLocal.y, screenLocal.halfRightLocal.z,
        brightnessLinear};
    ubo.screenUpLocal = {
        screenLocal.halfUpLocal.x, screenLocal.halfUpLocal.y, screenLocal.halfUpLocal.z,
        preset.ambientHemiStrength};
    ubo.screenNormalLocal = {
        screenLocal.normalLocal.x, screenLocal.normalLocal.y, screenLocal.normalLocal.z,
        emissiveScale};
    ubo.keyLightDirInt = {preset.keyDir[0], preset.keyDir[1], preset.keyDir[2], preset.keyIntensity};
    ubo.keyLightColor = {preset.keyColor[0], preset.keyColor[1], preset.keyColor[2], preset.skyAmbientIntensity};
    ubo.hemiGroundColor = {preset.groundColor[0], preset.groundColor[1], preset.groundColor[2], 0.0f};

    const uint32_t uboSlot = state.currentFrameIndex * kEyeCount + static_cast<uint32_t>(std::clamp(eye, 0, kEyeCount - 1));
    const uint32_t dynamicOffset = uboSlot * state.envSceneUboStride;
    std::memcpy(static_cast<uint8_t*>(state.envSceneUboMapped) + dynamicOffset, &ubo, sizeof(ubo));

    VkDeviceSize offset = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &state.envVertexBuffer, &offset);
    vkCmdBindIndexBuffer(cmd, state.envIndexBuffer, 0, VK_INDEX_TYPE_UINT32);

    const VkDescriptorSet sceneDs = state.envSceneDescriptorSet[state.ambientDisplayIndex];
    VkPipeline boundPipeline = VK_NULL_HANDLE;
    bool sceneBound = false;

    for (const EnvironmentDrawRange& range : state.envDrawRanges) {
        const size_t matIdx = static_cast<size_t>(
            std::clamp<int32_t>(range.materialIndex, 0, static_cast<int32_t>(state.envMaterials.size()) - 1));
        const EnvironmentMaterial& mat = state.envMaterials[matIdx];
        VkPipeline targetPipeline = (mat.doubleSided && state.envPipelineDoubleSided != VK_NULL_HANDLE)
            ? state.envPipelineDoubleSided
            : state.envPipeline;
        if (targetPipeline != boundPipeline) {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, targetPipeline);
            boundPipeline = targetPipeline;
        }
        if (!sceneBound && sceneDs != VK_NULL_HANDLE) {
            vkCmdBindDescriptorSets(
                cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, state.envPipelineLayout,
                0, 1, &sceneDs, 1, &dynamicOffset);
            sceneBound = true;
        }
        if (mat.set != VK_NULL_HANDLE) {
            vkCmdBindDescriptorSets(
                cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, state.envPipelineLayout,
                1, 1, &mat.set, 0, nullptr);
        }

        EnvironmentPushConstants pc{};
        pc.mvp = mvp;
        pc.baseColorFactor = {
            mat.baseColorFactor[0], mat.baseColorFactor[1], mat.baseColorFactor[2], mat.baseColorFactor[3]};
        pc.emissiveFactor = {
            mat.emissiveFactor[0], mat.emissiveFactor[1], mat.emissiveFactor[2], mat.metallicFactor};
        pc.materialParams = {
            mat.roughnessFactor,
            mat.occlusionStrength,
            mat.unlit ? 1.0f : 0.0f,
            (mat.emissiveTexture >= 0) ? 1.0f : 0.0f};
        vkCmdPushConstants(
            cmd, state.envPipelineLayout,
            VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
            0, sizeof(pc), &pc);

        vkCmdDrawIndexed(cmd, range.indexCount, 1, range.firstIndex, 0, 0);
        CountDrawCallIndexed(range.indexCount);
    }
}

// ============================================================================
// Modo Ambiente (halo de luz derivado do frame)
// ============================================================================
//
// F1 (CreateAmbientTarget): primeiro render target offscreen do app — ate
// aqui nao existia nenhum (grep de VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT
// retornava zero). 32x18 R8G8B8A8_UNORM, ping-pong (2 imagens).
// F2 (CreateAmbientDownsamplePipeline / RecordAmbientDownsample): reduz a
// textura YCbCr do frame de video pra essa grade pequena, 1x por frame
// (nao por olho — a cor de ambiente e monoscopica por definicao).
// F3 (CreateAmbientHaloPipeline / DrawAmbientHalo): quad atras da tela,
// amostra a textura reduzida com queda smoothstep na borda.
// F4 (suavizacao/gates): embutido em RecordAmbientDownsample (blend
// temporal por-textura) e em UpdateInteraction, vr_player_input_vulkan.h
// (state.ambientIntensity via MoveTowards, mesmos gates da secao 2.4 do
// relatorio + Passthrough, que passou a existir de verdade depois do
// relatorio original).

struct AmbientDownsamplePushConstants {
    float videoCrop[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    float blend = 0.0f;
};
static_assert(offsetof(AmbientDownsamplePushConstants, blend) == 16, "must match ambient_downsample.frag");

struct AmbientHaloPushConstants {
    Mat4 mvp;
    float insetScale;
    float edgeWidth;
    float intensity;
    float aspect; // screenScaleX / screenScaleY — corrige o falloff pra nao ficar esticado
};

// F1: cria o alvo offscreen (render pass + 2 imagens ping-pong + descriptor
// sets). Chamada 1x na inicializacao, DEPOIS de CreateUiPipeline — reusa
// state.uiSampler/state.uiDescriptorSetLayout (mesmo shape: sampler2D RGBA
// linear/clamp), entao esses dois precisam existir primeiro.
static void CreateAmbientTarget(AppState& state) {
    const VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
    VkFormatProperties formatProps{};
    vkGetPhysicalDeviceFormatProperties(state.vkPhysicalDevice, format, &formatProps);
    if (!(formatProps.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
        LOGE("Modo Ambiente: VK_FORMAT_R8G8B8A8_UNORM nao suportado como color attachment — halo desabilitado");
        return;
    }

    VkAttachmentDescription colorAttachment{};
    colorAttachment.format = format;
    colorAttachment.samples = VK_SAMPLE_COUNT_1_BIT;
    colorAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; // sobrescrito por inteiro a cada execucao
    colorAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    colorAttachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    colorAttachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    colorAttachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    colorAttachment.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; // pronto pra DrawAmbientHalo amostrar

    VkAttachmentReference colorRef{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};

    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colorRef;

    VkSubpassDependency dependency{};
    dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
    dependency.dstSubpass = 0;
    dependency.srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    dependency.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
    dependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

    VkRenderPassCreateInfo rpInfo{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpInfo.attachmentCount = 1;
    rpInfo.pAttachments = &colorAttachment;
    rpInfo.subpassCount = 1;
    rpInfo.pSubpasses = &subpass;
    rpInfo.dependencyCount = 1;
    rpInfo.pDependencies = &dependency;
    VKR(vkCreateRenderPass(state.vkDevice, &rpInfo, nullptr, &state.ambientRenderPass));

    for (int i = 0; i < 2; i++) {
        VkImageCreateInfo imgInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        imgInfo.imageType = VK_IMAGE_TYPE_2D;
        imgInfo.extent = {vrplayer::kAmbientTargetWidth, vrplayer::kAmbientTargetHeight, 1};
        imgInfo.mipLevels = 1;
        imgInfo.arrayLayers = 1;
        imgInfo.format = format;
        imgInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        imgInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        imgInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        imgInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imgInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        VKR(vkCreateImage(state.vkDevice, &imgInfo, nullptr, &state.ambientImage[i]));

        VkMemoryRequirements memReq{};
        vkGetImageMemoryRequirements(state.vkDevice, state.ambientImage[i], &memReq);
        VkMemoryAllocateInfo allocInfo{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocInfo.allocationSize = memReq.size;
        allocInfo.memoryTypeIndex = FindMemoryType(state, memReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VKR(vkAllocateMemory(state.vkDevice, &allocInfo, nullptr, &state.ambientImageMemory[i]));
        VKR(vkBindImageMemory(state.vkDevice, state.ambientImage[i], state.ambientImageMemory[i], 0));

        VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        viewInfo.image = state.ambientImage[i];
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format = format;
        viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VKR(vkCreateImageView(state.vkDevice, &viewInfo, nullptr, &state.ambientImageView[i]));

        VkFramebufferCreateInfo fbInfo{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fbInfo.renderPass = state.ambientRenderPass;
        fbInfo.attachmentCount = 1;
        fbInfo.pAttachments = &state.ambientImageView[i];
        fbInfo.width = vrplayer::kAmbientTargetWidth;
        fbInfo.height = vrplayer::kAmbientTargetHeight;
        fbInfo.layers = 1;
        VKR(vkCreateFramebuffer(state.vkDevice, &fbInfo, nullptr, &state.ambientFramebuffer[i]));
    }

    // Descriptor pool/sets proprios — reusa uiDescriptorSetLayout/uiSampler,
    // mas o pool de UI (state.uiDescriptorPool) ja esta cheio (3/3, ver
    // CreateUiPipeline), mesmo motivo de scrubOverlayDescriptorPool acima.
    VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2};
    VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    poolInfo.maxSets = 2;
    poolInfo.poolSizeCount = 1;
    poolInfo.pPoolSizes = &poolSize;
    VKR(vkCreateDescriptorPool(state.vkDevice, &poolInfo, nullptr, &state.ambientDescriptorPool));

    for (int i = 0; i < 2; i++) {
        VkDescriptorSetAllocateInfo dsAlloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dsAlloc.descriptorPool = state.ambientDescriptorPool;
        dsAlloc.descriptorSetCount = 1;
        dsAlloc.pSetLayouts = &state.uiDescriptorSetLayout;
        VKR(vkAllocateDescriptorSets(state.vkDevice, &dsAlloc, &state.ambientDescriptorSet[i]));

        VkDescriptorImageInfo imgInfo{};
        imgInfo.sampler = state.uiSampler;
        imgInfo.imageView = state.ambientImageView[i];
        imgInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet = state.ambientDescriptorSet[i];
        write.dstBinding = 0;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        write.pImageInfo = &imgInfo;
        vkUpdateDescriptorSets(state.vkDevice, 1, &write, 0, nullptr);
    }

    // As duas imagens comecam em VK_IMAGE_LAYOUT_UNDEFINED — mas o
    // descriptor set acima ja declara SHADER_READ_ONLY_OPTIMAL. Sem isso, a
    // PRIMEIRA execucao de RecordAmbientDownsample amostraria a imagem
    // "anterior" (ainda UNDEFINED) num layout que nao bate com o real —
    // erro de validacao, independente do blend descartar o valor lido.
    // Limpa pra preto e transiciona as duas 1x, fora do loop de frame.
    VkCommandBufferAllocateInfo cbAlloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbAlloc.commandPool = state.vkCommandPool;
    cbAlloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbAlloc.commandBufferCount = 1;
    VkCommandBuffer initCmd = VK_NULL_HANDLE;
    VKR(vkAllocateCommandBuffers(state.vkDevice, &cbAlloc, &initCmd));

    VkCommandBufferBeginInfo beginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VKR(vkBeginCommandBuffer(initCmd, &beginInfo));

    VkClearColorValue black{};
    for (int i = 0; i < 2; i++) {
        VkImageMemoryBarrier toDst{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        toDst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        toDst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toDst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toDst.image = state.ambientImage[i];
        toDst.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(initCmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, nullptr, 0, nullptr, 1, &toDst);

        VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(initCmd, state.ambientImage[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);

        VkImageMemoryBarrier toRead{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        toRead.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toRead.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        toRead.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        toRead.image = state.ambientImage[i];
        toRead.subresourceRange = range;
        vkCmdPipelineBarrier(initCmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
            0, 0, nullptr, 0, nullptr, 1, &toRead);
    }

    VKR(vkEndCommandBuffer(initCmd));
    VkSubmitInfo submitInfo{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &initCmd;
    VKR(vkQueueSubmit(state.vkQueue, 1, &submitInfo, VK_NULL_HANDLE));
    VKR(vkQueueWaitIdle(state.vkQueue));
    vkFreeCommandBuffers(state.vkDevice, state.vkCommandPool, 1, &initCmd);

    LOGI("Modo Ambiente: alvo offscreen %ux%u (ping-pong) criado com sucesso",
         vrplayer::kAmbientTargetWidth, vrplayer::kAmbientTargetHeight);
}

// F2: pipeline do passe de reducao — le a textura YCbCr do frame atual
// (set 0, reusa state.videoDescriptorSetLayout literalmente: e um sampler
// YCbCr IMUTAVEL, qualquer pipeline que leia o video tem que usar o MESMO
// layout, ver 1.3 item 3 do relatorio) e a textura "anterior" do ping-pong
// (set 1, reusa state.uiDescriptorSetLayout — sampler RGBA normal).
static void CreateAmbientDownsamplePipeline(AppState& state) {
    std::array<VkDescriptorSetLayout, 2> setLayouts = {
        state.videoDescriptorSetLayout, state.uiDescriptorSetLayout};

    VkPushConstantRange pcRange{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(AmbientDownsamplePushConstants)};
    VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layoutInfo.setLayoutCount = static_cast<uint32_t>(setLayouts.size());
    layoutInfo.pSetLayouts = setLayouts.data();
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges = &pcRange;
    VKR(vkCreatePipelineLayout(state.vkDevice, &layoutInfo, nullptr, &state.ambientDownsamplePipelineLayout));

    VkShaderModule vertModule = CreateShaderModule(state, kAmbientDownsampleVertSpirv, kAmbientDownsampleVertSpirv_size);
    VkShaderModule fragModule = CreateShaderModule(state, kAmbientDownsampleFragSpirv, kAmbientDownsampleFragSpirv_size);

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertModule;
    stages[0].pName = "main";
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragModule;
    stages[1].pName = "main";

    // Sem vertex buffer — fullscreen triangle via gl_VertexIndex (ambient_downsample.vert)
    VkPipelineVertexInputStateCreateInfo vertexInput{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};

    VkPipelineInputAssemblyStateCreateInfo inputAssembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineViewportStateCreateInfo viewportState{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewportState.viewportCount = 1;
    viewportState.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo rasterizer{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rasterizer.polygonMode = VK_POLYGON_MODE_FILL;
    rasterizer.cullMode = VK_CULL_MODE_NONE;
    rasterizer.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rasterizer.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo multisampling{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisampling.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineColorBlendAttachmentState colorBlendAttachment{};
    colorBlendAttachment.blendEnable = VK_FALSE;
    colorBlendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                           VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo colorBlending{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    colorBlending.attachmentCount = 1;
    colorBlending.pAttachments = &colorBlendAttachment;

    VkDynamicState dynamicStates[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamicState{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamicState.dynamicStateCount = 2;
    dynamicState.pDynamicStates = dynamicStates;

    VkPipelineDepthStencilStateCreateInfo depthStencil{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    depthStencil.depthTestEnable = VK_FALSE;
    depthStencil.depthWriteEnable = VK_FALSE;

    VkGraphicsPipelineCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pipelineInfo.stageCount = 2;
    pipelineInfo.pStages = stages;
    pipelineInfo.pVertexInputState = &vertexInput;
    pipelineInfo.pInputAssemblyState = &inputAssembly;
    pipelineInfo.pViewportState = &viewportState;
    pipelineInfo.pRasterizationState = &rasterizer;
    pipelineInfo.pMultisampleState = &multisampling;
    pipelineInfo.pColorBlendState = &colorBlending;
    pipelineInfo.pDepthStencilState = &depthStencil;
    pipelineInfo.pDynamicState = &dynamicState;
    pipelineInfo.layout = state.ambientDownsamplePipelineLayout;
    pipelineInfo.renderPass = state.ambientRenderPass;
    pipelineInfo.subpass = 0;
    VKR(vkCreateGraphicsPipelines(state.vkDevice, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &state.ambientDownsamplePipeline));

    vkDestroyShaderModule(state.vkDevice, fragModule, nullptr);
    vkDestroyShaderModule(state.vkDevice, vertModule, nullptr);
}

static void DestroyAmbientDownsamplePipeline(AppState& state) {
    if (state.ambientDownsamplePipeline != VK_NULL_HANDLE) {
        vkDestroyPipeline(state.vkDevice, state.ambientDownsamplePipeline, nullptr);
        state.ambientDownsamplePipeline = VK_NULL_HANDLE;
    }
    if (state.ambientDownsamplePipelineLayout != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(state.vkDevice, state.ambientDownsamplePipelineLayout, nullptr);
        state.ambientDownsamplePipelineLayout = VK_NULL_HANDLE;
    }
}

// F3: pipeline do halo — reusa state.uiDescriptorSetLayout (amostra a
// textura reduzida, RGBA normal); pipeline propria por causa do vertex
// layout/push constant/fragment diferentes de CreateUiPipeline (mas o
// bloco de alpha blending abaixo e uma copia literal do de la).
static void CreateAmbientHaloPipeline(AppState& state) {
    VkPushConstantRange pcRange{
        VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(AmbientHaloPushConstants)};
    VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layoutInfo.setLayoutCount = 1;
    layoutInfo.pSetLayouts = &state.uiDescriptorSetLayout;
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges = &pcRange;
    VKR(vkCreatePipelineLayout(state.vkDevice, &layoutInfo, nullptr, &state.ambientHaloPipelineLayout));

    VkShaderModule vertModule = CreateShaderModule(state, kAmbientVertSpirv, kAmbientVertSpirv_size);
    VkShaderModule fragModule = CreateShaderModule(state, kAmbientFragSpirv, kAmbientFragSpirv_size);

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertModule;
    stages[0].pName = "main";
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragModule;
    stages[1].pName = "main";

    // Mesmo vertex layout do quad de video (posicao + UV) — reusa videoVertexBuffer.
    VkVertexInputBindingDescription bindingDesc{0, 5 * sizeof(float), VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription attrs[2] = {
        {0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0},
        {1, 0, VK_FORMAT_R32G32_SFLOAT, 3 * sizeof(float)},
    };
    VkPipelineVertexInputStateCreateInfo vertexInput{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vertexInput.vertexBindingDescriptionCount = 1;
    vertexInput.pVertexBindingDescriptions = &bindingDesc;
    vertexInput.vertexAttributeDescriptionCount = 2;
    vertexInput.pVertexAttributeDescriptions = attrs;

    VkPipelineInputAssemblyStateCreateInfo inputAssembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;

    VkPipelineViewportStateCreateInfo viewportState{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewportState.viewportCount = 1;
    viewportState.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo rasterizer{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rasterizer.polygonMode = VK_POLYGON_MODE_FILL;
    rasterizer.cullMode = VK_CULL_MODE_NONE;
    rasterizer.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rasterizer.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo multisampling{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisampling.rasterizationSamples = state.msaaSamples;

    // Alpha blending (SRC_ALPHA / ONE_MINUS_SRC_ALPHA) — copia literal do
    // bloco de CreateUiPipeline.
    VkPipelineColorBlendAttachmentState blendAtt{};
    blendAtt.blendEnable = VK_TRUE;
    blendAtt.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    blendAtt.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    blendAtt.colorBlendOp = VK_BLEND_OP_ADD;
    blendAtt.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    blendAtt.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    blendAtt.alphaBlendOp = VK_BLEND_OP_ADD;
    blendAtt.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                               VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo colorBlending{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    colorBlending.attachmentCount = 1;
    colorBlending.pAttachments = &blendAtt;

    VkDynamicState dynamicStates[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamicState{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamicState.dynamicStateCount = 2;
    dynamicState.pDynamicStates = dynamicStates;

    // Sem depth test, de proposito (2.2 do relatorio): a ordem de gravacao
    // — halo sempre antes do quad de video — e o unico contrato de
    // profundidade. O render pass principal ganhou um depth buffer real
    // desde a versao original do relatorio (CreateRenderPass); manter o
    // halo fora do depth test evita que um bug futuro de reordenacao seja
    // mascarado pelo depth test em vez de aparecer visivelmente (o video
    // escreve depth, entao um halo "depois" seria descartado, nao
    // sobreposto — pior pra debugar).
    VkPipelineDepthStencilStateCreateInfo depthStencil{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    depthStencil.depthTestEnable = VK_FALSE;
    depthStencil.depthWriteEnable = VK_FALSE;

    VkGraphicsPipelineCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pipelineInfo.stageCount = 2;
    pipelineInfo.pStages = stages;
    pipelineInfo.pVertexInputState = &vertexInput;
    pipelineInfo.pInputAssemblyState = &inputAssembly;
    pipelineInfo.pViewportState = &viewportState;
    pipelineInfo.pRasterizationState = &rasterizer;
    pipelineInfo.pMultisampleState = &multisampling;
    pipelineInfo.pColorBlendState = &colorBlending;
    pipelineInfo.pDepthStencilState = &depthStencil;
    pipelineInfo.pDynamicState = &dynamicState;
    pipelineInfo.layout = state.ambientHaloPipelineLayout;
    pipelineInfo.renderPass = state.renderPass;
    pipelineInfo.subpass = 0;
    VKR(vkCreateGraphicsPipelines(state.vkDevice, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &state.ambientHaloPipeline));

    vkDestroyShaderModule(state.vkDevice, fragModule, nullptr);
    vkDestroyShaderModule(state.vkDevice, vertModule, nullptr);

    LOGI("Modo Ambiente: pipelines de reducao e halo criados com sucesso");
}

static void CreateAmbientPipelines(AppState& state) {
    if (state.ambientRenderPass == VK_NULL_HANDLE) return; // F1 falhou (formato nao suportado)
    CreateAmbientDownsamplePipeline(state);
    CreateAmbientHaloPipeline(state);
}

// F2 + metade de F4 (suavizacao temporal + decimacao): roda 1x por frame,
// chamada em RenderFrame com eye==0, ANTES do laco de olhos — a cor de
// ambiente e monoscopica, gravar isso por olho pagaria tudo em dobro
// (armadilha 1 do relatorio).
static void RecordAmbientDownsample(AppState& state, VkCommandBuffer cmd) {
    if ((state.ambientIntensity <= 0.001f && state.roomScreenGlowIntensity <= 0.001f) ||
        state.activeVideoFrame == nullptr ||
        state.ambientDownsamplePipeline == VK_NULL_HANDLE) {
        return;
    }

    state.ambientFrameCounter++;
    if (state.ambientFrameCounter % vrplayer::kAmbientDecimationFrames != 0) {
        return;
    }

    const int writeIdx = 1 - state.ambientDisplayIndex;
    const int readIdx = state.ambientDisplayIndex;

    const auto now = std::chrono::steady_clock::now();
    float elapsedSec = vrplayer::kAmbientColorBlendSeconds; // 1st update: full blend (avoids reading garbage)
    if (state.ambientLastUpdateValid) {
        elapsedSec = std::chrono::duration<float>(now - state.ambientLastUpdateTs).count();
    }
    state.ambientLastUpdateTs = now;
    state.ambientLastUpdateValid = true;
    const float blend = vrplayer::ComputeAmbientColorBlend(elapsedSec);

    VkRenderPassBeginInfo rpBegin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rpBegin.renderPass = state.ambientRenderPass;
    rpBegin.framebuffer = state.ambientFramebuffer[writeIdx];
    rpBegin.renderArea.extent = {vrplayer::kAmbientTargetWidth, vrplayer::kAmbientTargetHeight};
    vkCmdBeginRenderPass(cmd, &rpBegin, VK_SUBPASS_CONTENTS_INLINE);

    VkViewport viewport{0, 0, (float)vrplayer::kAmbientTargetWidth, (float)vrplayer::kAmbientTargetHeight, 0.0f, 1.0f};
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    VkRect2D scissor{{0, 0}, {vrplayer::kAmbientTargetWidth, vrplayer::kAmbientTargetHeight}};
    vkCmdSetScissor(cmd, 0, 1, &scissor);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, state.ambientDownsamplePipeline);
    std::array<VkDescriptorSet, 2> sets = {state.activeVideoFrame->descriptorSet, state.ambientDescriptorSet[readIdx]};
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, state.ambientDownsamplePipelineLayout,
        0, static_cast<uint32_t>(sets.size()), sets.data(), 0, nullptr);

    AmbientDownsamplePushConstants pc{};
    CopyVideoCrop(state.videoCropUv, pc.videoCrop);
    pc.blend = blend;
    vkCmdPushConstants(cmd, state.ambientDownsamplePipelineLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);

    vkCmdDraw(cmd, 3, 1, 0, 0);
    CountDrawCall(3);

    vkCmdEndRenderPass(cmd);

    state.ambientDisplayIndex = writeIdx;
}

// F3: desenha o halo. Chamada como PRIMEIRO draw do render pass principal
// (antes de DrawSkyboxIfLoaded/DrawEnvironmentIfLoaded na sequencia
// existente, que por sua vez ja rodam antes do quad de video) nos
// call-sites que so existem quando ha um frame de video real (RecordVideoFlat
// e o ramo nao-esfera/nao-cubemap de RecordStereoFrame) — RecordFallbackQuad
// e RecordPhotoFrame nao chamam esta funcao (sem video, sem cor pra derivar).
static void DrawAmbientHalo(AppState& state, VkCommandBuffer cmd, const Mat4& proj, const Mat4& view, XrVector3f headCenter) {
    if (state.ambientIntensity <= 0.001f || state.ambientHaloPipeline == VK_NULL_HANDLE || state.currentEnvironmentId != "void") {
        return;
    }

    SceneTransforms scene = ComputeSceneTransforms(state, headCenter);
    Mat4 haloModel = Mat4Multiply(
        scene.screenModelNoScale,
        Mat4Scale(state.screenScaleX * vrplayer::kAmbientHaloScale,
                  state.screenScaleY * vrplayer::kAmbientHaloScale, 1.0f));

    AmbientHaloPushConstants pc{};
    pc.mvp = Mat4Multiply(Mat4Multiply(proj, view), haloModel);
    pc.insetScale = 1.0f / vrplayer::kAmbientHaloScale;
    pc.edgeWidth = vrplayer::kAmbientEdgeWidth;
    pc.intensity = state.ambientIntensity;
    pc.aspect = (state.screenScaleY > 0.0001f) ? (state.screenScaleX / state.screenScaleY) : 1.0f;

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, state.ambientHaloPipeline);
    VkDeviceSize offset = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &state.videoVertexBuffer, &offset);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, state.ambientHaloPipelineLayout,
        0, 1, &state.ambientDescriptorSet[state.ambientDisplayIndex], 0, nullptr);
    vkCmdPushConstants(cmd, state.ambientHaloPipelineLayout,
        VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);
    vkCmdDraw(cmd, 4, 1, 0, 0);
    CountDrawCall(4);
}

static void DestroyAmbientResources(AppState& state) {
    if (state.ambientHaloPipeline != VK_NULL_HANDLE) {
        vkDestroyPipeline(state.vkDevice, state.ambientHaloPipeline, nullptr);
        state.ambientHaloPipeline = VK_NULL_HANDLE;
    }
    if (state.ambientHaloPipelineLayout != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(state.vkDevice, state.ambientHaloPipelineLayout, nullptr);
        state.ambientHaloPipelineLayout = VK_NULL_HANDLE;
    }
    if (state.ambientDownsamplePipeline != VK_NULL_HANDLE) {
        vkDestroyPipeline(state.vkDevice, state.ambientDownsamplePipeline, nullptr);
        state.ambientDownsamplePipeline = VK_NULL_HANDLE;
    }
    if (state.ambientDownsamplePipelineLayout != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(state.vkDevice, state.ambientDownsamplePipelineLayout, nullptr);
        state.ambientDownsamplePipelineLayout = VK_NULL_HANDLE;
    }
    if (state.ambientDescriptorPool != VK_NULL_HANDLE) {
        vkDestroyDescriptorPool(state.vkDevice, state.ambientDescriptorPool, nullptr);
        state.ambientDescriptorPool = VK_NULL_HANDLE;
    }
    for (int i = 0; i < 2; i++) {
        if (state.ambientFramebuffer[i] != VK_NULL_HANDLE) {
            vkDestroyFramebuffer(state.vkDevice, state.ambientFramebuffer[i], nullptr);
            state.ambientFramebuffer[i] = VK_NULL_HANDLE;
        }
        if (state.ambientImageView[i] != VK_NULL_HANDLE) {
            vkDestroyImageView(state.vkDevice, state.ambientImageView[i], nullptr);
            state.ambientImageView[i] = VK_NULL_HANDLE;
        }
        if (state.ambientImage[i] != VK_NULL_HANDLE) {
            vkDestroyImage(state.vkDevice, state.ambientImage[i], nullptr);
            state.ambientImage[i] = VK_NULL_HANDLE;
        }
        if (state.ambientImageMemory[i] != VK_NULL_HANDLE) {
            vkFreeMemory(state.vkDevice, state.ambientImageMemory[i], nullptr);
            state.ambientImageMemory[i] = VK_NULL_HANDLE;
        }
    }
    if (state.ambientRenderPass != VK_NULL_HANDLE) {
        vkDestroyRenderPass(state.vkDevice, state.ambientRenderPass, nullptr);
        state.ambientRenderPass = VK_NULL_HANDLE;
    }
}

// Clears to the pure black the intro composition fades to, so the Home panel layer showing it has no visible edge.
// Opaque even with passthrough active: the intro replaces the real world too.
static void RecordIntroBackdrop(AppState& state, VkCommandBuffer cmd, VkFramebuffer framebuffer, VkExtent2D extent) {
    std::array<VkClearValue, 2> clearValues{};
    clearValues[0].color = {{0.0f, 0.0f, 0.0f, 1.0f}};
    clearValues[1].depthStencil = {1.0f, 0};

    VkRenderPassBeginInfo renderPassBegin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    renderPassBegin.renderPass = state.renderPass;
    renderPassBegin.framebuffer = framebuffer;
    renderPassBegin.renderArea.offset = {0, 0};
    renderPassBegin.renderArea.extent = extent;
    renderPassBegin.clearValueCount = static_cast<uint32_t>(clearValues.size());
    renderPassBegin.pClearValues = clearValues.data();
    vkCmdBeginRenderPass(cmd, &renderPassBegin, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdEndRenderPass(cmd);
}

// Acquires the second screen's frame from the decoder's queue family. Like the main video's barrier, it must be
// recorded before the eye's render pass begins.
static void RecordSecondScreenAcquire(AppState& state, VkCommandBuffer cmd) {
    const VideoFrame* frame = state.second.activeVideoFrame;
    if (!SecondScreenShown(state) || frame == nullptr) {
        return;
    }
    VkImageMemoryBarrier imgBarrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    imgBarrier.srcAccessMask = VK_ACCESS_NONE;
    imgBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    imgBarrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    imgBarrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    imgBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
    imgBarrier.dstQueueFamilyIndex = state.vkQueueFamilyIndex;
    imgBarrier.image = frame->image;
    imgBarrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr,
                         0, nullptr, 1, &imgBarrier);
}

// Draws the second screen as an opaque flat quad in the eye buffer, inside the render pass the caller opened. It
// never uses a direct composition layer: the layer budget and VideoLayerState are the main screen's, and the eye
// buffer already depth-sorts it against the main screen, its hole and the room.
static void DrawSecondScreen(AppState& state, VkCommandBuffer cmd) {
    const VideoFrame* frame = state.second.activeVideoFrame;
    if (!SecondScreenShown(state) || frame == nullptr) {
        return;
    }
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, state.videoPipeline);
    VkDeviceSize offset = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &state.videoVertexBuffer, &offset);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, state.videoPipelineLayout, 0, 1,
                            &frame->descriptorSet, 0, nullptr);

    VideoPushConstants pc{};
    pc.mvp = state.second.mvp;
    CopyVideoCrop(state.second.videoCropUv, pc.videoCrop);
    pc.isHdr = state.second.isHdr;
    pc.hdrLuminance = get_hdr_luminance();
    pc.texelWidth = 1.0f / static_cast<float>(frame->width > 0 ? frame->width : 1920);
    pc.texelHeight = 1.0f / static_cast<float>(frame->height > 0 ? frame->height : 1080);
    pc.colorTemperature = get_night_mode_enabled() ? -3000.0f : get_color_temperature();
    vkCmdPushConstants(cmd, state.videoPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                       sizeof(pc), &pc);
    vkCmdDraw(cmd, 4, 1, 0, 0);
    CountDrawCall(4);
}

void RecordFallbackQuad(
    AppState& state, VkCommandBuffer cmd, VkFramebuffer framebuffer, VkExtent2D extent, const Mat4& mvp,
    const Mat4& proj, const Mat4& view, XrVector3f headCenter, XrVector3f eyePos, int eye) {
    RecordSecondScreenAcquire(state, cmd);
    std::array<VkClearValue, 2> clearValues{};
    // preto quase puro — ambiente escuro de cinema (alpha 0 quando passthrough ativo)
    clearValues[0].color = {{0.02f, 0.02f, 0.05f, PassthroughEnvAlpha(state)}};
    clearValues[1].depthStencil = {1.0f, 0};

    VkRenderPassBeginInfo renderPassBegin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    renderPassBegin.renderPass = state.renderPass;
    renderPassBegin.framebuffer = framebuffer;
    renderPassBegin.renderArea.offset = {0, 0};
    renderPassBegin.renderArea.extent = extent;
    renderPassBegin.clearValueCount = static_cast<uint32_t>(clearValues.size());
    renderPassBegin.pClearValues = clearValues.data();
    vkCmdBeginRenderPass(cmd, &renderPassBegin, VK_SUBPASS_CONTENTS_INLINE);

    VkViewport viewport{};
    viewport.width = static_cast<float>(extent.width);
    viewport.height = static_cast<float>(extent.height);
    viewport.minDepth = 0.0f;
    viewport.maxDepth = 1.0f;
    vkCmdSetViewport(cmd, 0, 1, &viewport);

    VkRect2D scissor{{0, 0}, extent};
    vkCmdSetScissor(cmd, 0, 1, &scissor);

    DrawEnvironmentIfLoaded(state, cmd, proj, view, headCenter, eyePos, eye);
    DrawSecondScreen(state, cmd);

    if (vrplayer::ShouldDrawFallbackScreenQuad(state.hasActiveMedia)) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, state.pipeline);

        VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &state.quadVertexBuffer, &offset);

        QuadPushConstants pushConstants{};
        pushConstants.mvp = mvp;
        pushConstants.color[0] = 0.05f; // quad muito escuro, quase invisivel
        pushConstants.color[1] = 0.05f;
        pushConstants.color[2] = 0.08f;
        pushConstants.color[3] = 1.0f;
        vkCmdPushConstants(
            cmd, state.pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(pushConstants),
            &pushConstants);

        vkCmdDraw(cmd, 4, 1, 0, 0);
        CountDrawCall(4);
    }

    // Drawn after opaque geometry to maximize Early-Z / LRZ rejection on Adreno.
    DrawSkyboxIfLoaded(state, cmd, proj, view);
    DrawParticlesIfEnabled(state, cmd, proj, view, headCenter);

    DrawUiQuads(state, cmd, proj, view, headCenter);
    DrawEnvironmentFade(state, cmd);

    vkCmdEndRenderPass(cmd);
}

// Libera todos os recursos Vulkan (VkImage, VkDeviceMemory, VkImageView, descriptor sets)
// associados aos AHardwareBuffers em cache. Chamado ao parar a reproducao, ao iniciar uma nova
// sessao de video, ou durante o shutdown do aplicativo.
void ClearVideoImageCache(AppState& state, VideoImageCache& cache) {
    if (state.vkDevice == VK_NULL_HANDLE || cache.empty()) return;
    LOGI("Cache de video: liberando %zu imagens da GPU", cache.size());
    for (auto& [buf, frame] : cache) {
        if (frame.descriptorSet != VK_NULL_HANDLE && state.videoDescriptorPool != VK_NULL_HANDLE) {
            vkFreeDescriptorSets(state.vkDevice, state.videoDescriptorPool, 1, &frame.descriptorSet);
            frame.descriptorSet = VK_NULL_HANDLE;
        }
        if (frame.imageView != VK_NULL_HANDLE) {
            vkDestroyImageView(state.vkDevice, frame.imageView, nullptr);
            frame.imageView = VK_NULL_HANDLE;
        }
        if (frame.image != VK_NULL_HANDLE) {
            vkDestroyImage(state.vkDevice, frame.image, nullptr);
            frame.image = VK_NULL_HANDLE;
        }
        if (frame.memory != VK_NULL_HANDLE) {
            vkFreeMemory(state.vkDevice, frame.memory, nullptr);
            frame.memory = VK_NULL_HANDLE;
        }
    }
    cache.clear();
}

void ClearVideoImageCache(AppState& state) {
    ClearVideoImageCache(state, state.videoImageCache);
}

// Drops the second screen's imported frames. Its buffers may still be read by frames in flight, so this waits for
// them first; it runs only when the second screen's source changes or closes.
void ReleaseSecondScreenFrames(AppState& state) {
    SecondScreenState& second = state.second;
    if (!second.imageCache.empty()) {
        WaitForAllFences(state);
        ClearVideoImageCache(state, second.imageCache);
    }
    second.activeVideoFrame = nullptr;
    second.lastVideoBuffer = nullptr;
    second.videoCropUv = {};
    second.contentAspect = vrplayer::kDefaultAspectRatio;
    second.isHdr = 0;
    // The quad follows contentAspect: a new source with the old source's aspect would otherwise keep the old shape.
    second.screen.scale = vrplayer::ComputeUserBoundFit(second.contentAspect, second.screen.boundWidth);
    second.unavailableNotified = false;
}

static void RebuildYcbcrPipelines(AppState& state, const vrplayer::YcbcrFormatKey& key) {
    // 1. Drain GPU queue so no pending draw call uses the retiring pipelines or layouts
    if (state.vkQueue != VK_NULL_HANDLE) {
        VKR(vkQueueWaitIdle(state.vkQueue));
    }

    // 2. Free all cached video frames tied to the old descriptor pool / conversion, the second screen's included
    ClearVideoImageCache(state);
    ReleaseSecondScreenFrames(state);

    // 3. Invalidate direct video layer state and destroy its conversion pipeline
    InvalidateVideoLayerImages(state);
    DestroyVideoLayerConversionPipeline(state, state.videoLayer.pipelineLayout, state.videoLayer.pipeline);

    // 4. Destroy stereo and ambient pipelines sharing videoDescriptorSetLayout
    DestroyStereoPipelines(state);
    DestroyAmbientDownsamplePipeline(state);

    // 5. Destroy eye-buffer video pipeline, layouts, descriptor pool, sampler and conversion
    if (state.videoPipeline != VK_NULL_HANDLE) {
        vkDestroyPipeline(state.vkDevice, state.videoPipeline, nullptr);
        state.videoPipeline = VK_NULL_HANDLE;
    }
    if (state.videoPipelineLayout != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(state.vkDevice, state.videoPipelineLayout, nullptr);
        state.videoPipelineLayout = VK_NULL_HANDLE;
    }
    if (state.videoDescriptorPool != VK_NULL_HANDLE) {
        vkDestroyDescriptorPool(state.vkDevice, state.videoDescriptorPool, nullptr);
        state.videoDescriptorPool = VK_NULL_HANDLE;
    }
    if (state.videoDescriptorSetLayout != VK_NULL_HANDLE) {
        vkDestroyDescriptorSetLayout(state.vkDevice, state.videoDescriptorSetLayout, nullptr);
        state.videoDescriptorSetLayout = VK_NULL_HANDLE;
    }
    if (state.videoSampler != VK_NULL_HANDLE) {
        vkDestroySampler(state.vkDevice, state.videoSampler, nullptr);
        state.videoSampler = VK_NULL_HANDLE;
    }
    if (state.ycbcrConversion != VK_NULL_HANDLE) {
        auto pfnDestroyYcbcrConversion = reinterpret_cast<PFN_vkDestroySamplerYcbcrConversion>(
            vkGetDeviceProcAddr(state.vkDevice, "vkDestroySamplerYcbcrConversion"));
        if (pfnDestroyYcbcrConversion) {
            pfnDestroyYcbcrConversion(state.vkDevice, state.ycbcrConversion, nullptr);
        }
        state.ycbcrConversion = VK_NULL_HANDLE;
    }

    // 6. Build new YCbCr conversion, sampler, layouts, pool, and eye-buffer pipeline
    CreateYcbcrAndVideoPipeline(state, key);

    // 7. Recreate dependent pipelines using the new videoDescriptorSetLayout
    CreateVideoLayerConversionPipeline(state, state.videoDescriptorSetLayout, VK_FALSE, state.videoLayer.pipelineLayout,
                                       state.videoLayer.pipeline);
    CreateStereoPipeline(state);
    CreateAmbientDownsamplePipeline(state);

    // 8. Update active key
    state.currentYcbcrKey = key;
    state.hasYcbcrKey = true;
}

// Stage 3: imports an AHardwareBuffer as a VkImage via VK_ANDROID_external_memory_android_hardware_buffer, creates
// its ImageView and allocates a descriptor set for it. The result is stored in `cache` and a pointer to the entry is
// returned.
//
// Returns nullptr when the buffer cannot be imported (driver error, etc.); the caller then falls back to the solid
// quad.
//
// `allowYcbcrRebuild` is false for the second screen: there is one YCbCr conversion for both screens, and letting
// each decoder rebuild it for its own format would rebuild it on every alternating frame and wipe the other
// screen's cache each time. A second-screen frame in another format is not imported (nullptr).
VideoFrame* GetOrImportVideoFrame(AppState& state, AHardwareBuffer* buffer, VideoImageCache& cache,
                                  uint64_t& cacheClock, bool allowYcbcrRebuild) {
    // Verificar cache primeiro (equivalente ao m_eglImageCache)
    auto it = cache.find(buffer);
    if (it != cache.end()) {
        it->second.lastUsedFrame = ++cacheClock;
        return &it->second;
    }

    // Evicao LRU de verdade: remove a entrada com o MENOR lastUsedFrame, nao
    // unordered_map::begin() (bucket arbitrario do hash — a versao anterior
    // dizia "LRU" no comentario mas nao era; achado ao investigar por que o
    // logcat de hardware mostrava evicao em todo frame, ver
    // docs/NETWORK-IO-PERFORMANCE.md).
    if (cache.size() >= kVideoImageCacheLimit) {
        auto oldest = cache.begin();
        for (auto candidate = cache.begin(); candidate != cache.end(); ++candidate) {
            if (candidate->second.lastUsedFrame < oldest->second.lastUsedFrame) {
                oldest = candidate;
            }
        }
        VideoFrame& oldFrame = oldest->second;
        if (oldFrame.descriptorSet != VK_NULL_HANDLE) {
            vkFreeDescriptorSets(
                state.vkDevice, state.videoDescriptorPool, 1, &oldFrame.descriptorSet);
        }
        if (oldFrame.imageView != VK_NULL_HANDLE) {
            vkDestroyImageView(state.vkDevice, oldFrame.imageView, nullptr);
        }
        if (oldFrame.image != VK_NULL_HANDLE) {
            vkDestroyImage(state.vkDevice, oldFrame.image, nullptr);
        }
        if (oldFrame.memory != VK_NULL_HANDLE) {
            vkFreeMemory(state.vkDevice, oldFrame.memory, nullptr);
        }
        cache.erase(oldest);
        LOGI("Cache de video: evicao de entrada antiga");
    }

    // Consultar propriedades do AHardwareBuffer para Vulkan
    auto pfnGetProperties = reinterpret_cast<PFN_vkGetAndroidHardwareBufferPropertiesANDROID>(
        vkGetDeviceProcAddr(state.vkDevice, "vkGetAndroidHardwareBufferPropertiesANDROID"));
    if (!pfnGetProperties) {
        LOGE("vkGetAndroidHardwareBufferPropertiesANDROID nao disponivel");
        return nullptr;
    }

    VkAndroidHardwareBufferFormatPropertiesANDROID formatProps{
        VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID};
    VkAndroidHardwareBufferPropertiesANDROID hwbProps{
        VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID};
    hwbProps.pNext = &formatProps;

    VkResult probeResult = pfnGetProperties(state.vkDevice, buffer, &hwbProps);
    if (probeResult != VK_SUCCESS) {
        LOGE("vkGetAndroidHardwareBufferPropertiesANDROID falhou: %d", probeResult);
        return nullptr;
    }

    // Per-format YCbCr conversion and dependent pipeline rebuild (Issue #151)
    vrplayer::YcbcrFormatKey key = vrplayer::YcbcrFormatKey::FromAndroidProperties(formatProps);
    if (!state.hasYcbcrKey || state.currentYcbcrKey != key) {
        if (!allowYcbcrRebuild) {
            return nullptr;
        }
        LOGI("Video: YCbCr format change detected (model=%d range=%d externalFormat=0x%llx)",
             static_cast<int>(key.ycbcrModel), static_cast<int>(key.ycbcrRange),
             static_cast<unsigned long long>(key.externalFormat));
        RebuildYcbcrPipelines(state, key);
    }

    // Criar VkImage vinculada ao AHardwareBuffer externo
    VkExternalMemoryImageCreateInfo extMemInfo{
        VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    extMemInfo.handleTypes =
        VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;

    VkExternalFormatANDROID extFormat{VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID};
    extFormat.pNext = &extMemInfo;
    extFormat.externalFormat = key.externalFormat;

    // Consultar dimensoes do AHardwareBuffer
    AHardwareBuffer_Desc hwbDesc{};
    AHardwareBuffer_describe(buffer, &hwbDesc);

    VkImageCreateInfo imageCreateInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    imageCreateInfo.pNext = (key.format == VK_FORMAT_UNDEFINED) ? static_cast<void*>(&extFormat)
                                                                 : static_cast<void*>(&extMemInfo);
    imageCreateInfo.imageType = VK_IMAGE_TYPE_2D;
    imageCreateInfo.format = key.format; // formato externo ou conhecido
    imageCreateInfo.extent = {hwbDesc.width, hwbDesc.height, 1};
    imageCreateInfo.mipLevels = 1;
    imageCreateInfo.arrayLayers = 1;
    imageCreateInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageCreateInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageCreateInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    imageCreateInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imageCreateInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VideoFrame frame{};
    frame.width = hwbDesc.width;
    frame.height = hwbDesc.height;
    VkResult createResult =
        vkCreateImage(state.vkDevice, &imageCreateInfo, nullptr, &frame.image);
    if (createResult != VK_SUCCESS) {
        LOGE("vkCreateImage para AHardwareBuffer falhou: %d", createResult);
        return nullptr;
    }

    // Alocar memoria e vincular ao AHardwareBuffer via import
    auto pfnImport = reinterpret_cast<PFN_vkGetMemoryAndroidHardwareBufferANDROID>(
        vkGetDeviceProcAddr(state.vkDevice, "vkGetMemoryAndroidHardwareBufferANDROID"));
    (void)pfnImport; // usada indiretamente via VkImportAndroidHardwareBufferInfoANDROID

    VkImportAndroidHardwareBufferInfoANDROID importInfo{
        VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID};
    importInfo.buffer = buffer;

    VkMemoryDedicatedAllocateInfo dedicatedAlloc{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    dedicatedAlloc.pNext = &importInfo;
    dedicatedAlloc.image = frame.image;

    VkMemoryAllocateInfo memAllocInfo{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    memAllocInfo.pNext = &dedicatedAlloc;
    memAllocInfo.allocationSize = hwbProps.allocationSize;
    // VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT: o AHardwareBuffer ja vive na GPU
    memAllocInfo.memoryTypeIndex =
        FindMemoryType(state, hwbProps.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

    VkResult memResult =
        vkAllocateMemory(state.vkDevice, &memAllocInfo, nullptr, &frame.memory);
    if (memResult != VK_SUCCESS) {
        LOGE("vkAllocateMemory para AHardwareBuffer falhou: %d", memResult);
        vkDestroyImage(state.vkDevice, frame.image, nullptr);
        return nullptr;
    }

    VkBindImageMemoryInfo bindInfo{VK_STRUCTURE_TYPE_BIND_IMAGE_MEMORY_INFO};
    bindInfo.image = frame.image;
    bindInfo.memory = frame.memory;
    bindInfo.memoryOffset = 0;

    auto pfnBindImageMemory2 = reinterpret_cast<PFN_vkBindImageMemory2KHR>(
        vkGetDeviceProcAddr(state.vkDevice, "vkBindImageMemory2KHR"));
    if (!pfnBindImageMemory2) {
        LOGE("vkBindImageMemory2KHR nao disponivel");
        vkFreeMemory(state.vkDevice, frame.memory, nullptr);
        vkDestroyImage(state.vkDevice, frame.image, nullptr);
        return nullptr;
    }
    VkResult bindResult = pfnBindImageMemory2(state.vkDevice, 1, &bindInfo);
    if (bindResult != VK_SUCCESS) {
        LOGE("vkBindImageMemory2KHR falhou: %d", bindResult);
        vkFreeMemory(state.vkDevice, frame.memory, nullptr);
        vkDestroyImage(state.vkDevice, frame.image, nullptr);
        return nullptr;
    }

    // Criar VkImageView com a YcbcrConversion embutida
    VkSamplerYcbcrConversionInfo viewConvInfo{VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO};
    viewConvInfo.conversion = state.ycbcrConversion;

    VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    viewInfo.pNext = &viewConvInfo;
    viewInfo.image = frame.image;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = key.format; // deve coincidir com a imagem
    viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    viewInfo.subresourceRange.levelCount = 1;
    viewInfo.subresourceRange.layerCount = 1;

    VkResult viewResult =
        vkCreateImageView(state.vkDevice, &viewInfo, nullptr, &frame.imageView);
    if (viewResult != VK_SUCCESS) {
        LOGE("vkCreateImageView para video falhou: %d", viewResult);
        vkFreeMemory(state.vkDevice, frame.memory, nullptr);
        vkDestroyImage(state.vkDevice, frame.image, nullptr);
        return nullptr;
    }

    // Alocar descriptor set e atualizar com a ImageView
    VkDescriptorSetAllocateInfo dsAllocInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsAllocInfo.descriptorPool = state.videoDescriptorPool;
    dsAllocInfo.descriptorSetCount = 1;
    dsAllocInfo.pSetLayouts = &state.videoDescriptorSetLayout;
    VkResult dsResult =
        vkAllocateDescriptorSets(state.vkDevice, &dsAllocInfo, &frame.descriptorSet);
    if (dsResult != VK_SUCCESS) {
        LOGE("vkAllocateDescriptorSets para video falhou: %d", dsResult);
        vkDestroyImageView(state.vkDevice, frame.imageView, nullptr);
        vkFreeMemory(state.vkDevice, frame.memory, nullptr);
        vkDestroyImage(state.vkDevice, frame.image, nullptr);
        return nullptr;
    }

    VkDescriptorImageInfo dsImageInfo{};
    // O sampler e imutavel no layout — nao precisa ser passado aqui.
    dsImageInfo.imageView = frame.imageView;
    dsImageInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VkDescriptorImageInfo lutImageInfo{};
    lutImageInfo.sampler = state.lutSampler;
    lutImageInfo.imageView = state.lutImageView;
    lutImageInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VkWriteDescriptorSet writeDs[2]{};
    writeDs[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writeDs[0].dstSet = frame.descriptorSet;
    writeDs[0].dstBinding = 0;
    writeDs[0].descriptorCount = 1;
    writeDs[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writeDs[0].pImageInfo = &dsImageInfo;

    writeDs[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writeDs[1].dstSet = frame.descriptorSet;
    writeDs[1].dstBinding = 1;
    writeDs[1].descriptorCount = 1;
    writeDs[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writeDs[1].pImageInfo = &lutImageInfo;
    vkUpdateDescriptorSets(state.vkDevice, 2, writeDs, 0, nullptr);

    LOGI("Cache de video: importado AHardwareBuffer %p (%ux%u)",
         static_cast<void*>(buffer), hwbDesc.width, hwbDesc.height);

    frame.lastUsedFrame = ++cacheClock;
    auto [inserted, ok] = cache.emplace(buffer, frame);
    (void)ok;
    return &inserted->second;
}

VideoFrame* GetOrImportVideoFrame(AppState& state, AHardwareBuffer* buffer) {
    return GetOrImportVideoFrame(state, buffer, state.videoImageCache, state.videoFrameCacheClock, true);
}

// Estagio 3: grava o frame de video Flat2D na swapchain via o pipeline de
// textura YCbCr com suporte a upscaling SGSR1.
void RecordVideoFlat(
    AppState& state, VkCommandBuffer cmd, VkFramebuffer framebuffer, VkExtent2D extent,
    const Mat4& mvp, const Mat4& proj, const Mat4& view, XrVector3f headCenter,
    XrVector3f eyePos, int eye, VideoFrame* videoFrame) {
    RecordSecondScreenAcquire(state, cmd);
    // Transicionar a imagem de video para SHADER_READ_ONLY antes do render pass.
    // O AHardwareBuffer e preenchido pelo MediaCodec fora da fila Vulkan;
    // a barreira garante visibilidade para o fragment shader.
    VkImageMemoryBarrier imgBarrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    imgBarrier.srcAccessMask = VK_ACCESS_NONE;
    imgBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    imgBarrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    imgBarrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    imgBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
    imgBarrier.dstQueueFamilyIndex = state.vkQueueFamilyIndex;
    imgBarrier.image = videoFrame->image;
    imgBarrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    imgBarrier.subresourceRange.levelCount = 1;
    imgBarrier.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(
        cmd,
        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        0, 0, nullptr, 0, nullptr, 1, &imgBarrier);

    std::array<VkClearValue, 2> clearValues{};
    // preto ao redor do video (alpha 0 quando passthrough ativo — revela o mundo real)
    clearValues[0].color = {{0.0f, 0.0f, 0.0f, PassthroughEnvAlpha(state)}};
    clearValues[1].depthStencil = {1.0f, 0};

    VkRenderPassBeginInfo renderPassBegin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    renderPassBegin.renderPass = state.renderPass;
    renderPassBegin.framebuffer = framebuffer;
    renderPassBegin.renderArea.offset = {0, 0};
    renderPassBegin.renderArea.extent = extent;
    renderPassBegin.clearValueCount = static_cast<uint32_t>(clearValues.size());
    renderPassBegin.pClearValues = clearValues.data();
    vkCmdBeginRenderPass(cmd, &renderPassBegin, VK_SUBPASS_CONTENTS_INLINE);

    VkViewport viewport{};
    viewport.width = static_cast<float>(extent.width);
    viewport.height = static_cast<float>(extent.height);
    viewport.minDepth = 0.0f;
    viewport.maxDepth = 1.0f;
    vkCmdSetViewport(cmd, 0, 1, &viewport);

    VkRect2D scissor{{0, 0}, extent};
    vkCmdSetScissor(cmd, 0, 1, &scissor);

    DrawEnvironmentIfLoaded(state, cmd, proj, view, headCenter, eyePos, eye);
    DrawAmbientHalo(state, cmd, proj, view, headCenter);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, state.videoPipeline);

    const bool isCurved = (state.screenCurvature > 1e-4f);
    VkBuffer targetVb = isCurved ? state.curvedVideoVertexBuffer : state.videoVertexBuffer;
    uint32_t vertexCount = isCurved ? state.curvedVideoVertexCount : 4;

    VkDeviceSize offset = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &targetVb, &offset);

    vkCmdBindDescriptorSets(
        cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
        state.videoPipelineLayout, 0, 1, &videoFrame->descriptorSet, 0, nullptr);

    VideoPushConstants pc{};
    pc.mvp = mvp;
    CopyVideoCrop(state.videoCropUv, pc.videoCrop);
    pc.sharpness = state.upscalingSharpness;
    pc.hdrLuminance = get_hdr_luminance();
    pc.isHdr = state.isHdr;
    // Texel size of the whole buffer: the shader offsets its taps in texture UV, which spans the padding too.
    float vw = (videoFrame->width > 0) ? static_cast<float>(videoFrame->width) : 1920.0f;
    float vh = (videoFrame->height > 0) ? static_cast<float>(videoFrame->height) : 1080.0f;
    pc.texelWidth = 1.0f / vw;
    pc.texelHeight = 1.0f / vh;
    const int rawChromaMode = static_cast<int>(get_chroma_key_enabled());
    // Chroma Key e Packed Alpha SÓ devem ser executados se o Passthrough estiver realmente ATIVO.
    // Sem passthrough (ambientes Cinema, Espaço, Skybox, Void), o fundo deve permanecer 100% opaco.
    // Vídeos Flat 2D só suportam Chroma Key (modo 1); Packed Alpha (modo 2) é exclusivo de SBS estéreo.
    pc.chromaKeyEnabled = (state.passthroughActive && rawChromaMode == 1) ? 1 : 0;
    pc.chromaColorRgb = get_chroma_key_color();
    pc.chromaSimilarity = get_chroma_key_similarity();
    pc.chromaSmoothness = get_chroma_key_smoothness();
    pc.colorTemperature = get_night_mode_enabled() ? -3000.0f : get_color_temperature();
    vkCmdPushConstants(
        cmd, state.videoPipelineLayout,
        VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
        0, sizeof(pc), &pc);

    vkCmdDraw(cmd, vertexCount, 1, 0, 0);
    CountDrawCall(vertexCount);
    DrawSecondScreen(state, cmd);

    // Drawn after opaque room + screen for Early-Z / LRZ savings on Adreno.
    DrawSkyboxIfLoaded(state, cmd, proj, view);
    DrawParticlesIfEnabled(state, cmd, proj, view, headCenter);

    // Preview de arrasto (T-seek-ux): mesmo transform do quad de video
    // (Flat2D), reaproveitando o pipeline de UI (RGBA8 simples, sem YCbCr).
    if (g_scrubOverlayVisible.load() && state.scrubOverlayReady) {
        VkDeviceSize ovOffset = 0;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, state.uiPipeline);
        vkCmdBindVertexBuffers(cmd, 0, 1, &targetVb, &ovOffset);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
            state.uiPipelineLayout, 0, 1, &state.scrubOverlayDescriptorSet, 0, nullptr);
        UiPushConstants ovpc{};
        ovpc.mvp = mvp;
        ovpc.alpha = 1.0f;
        vkCmdPushConstants(cmd, state.uiPipelineLayout,
            VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(ovpc), &ovpc);
        vkCmdDraw(cmd, vertexCount, 1, 0, 0);
        CountDrawCall(vertexCount);
    }

    DrawUiQuads(state, cmd, proj, view, headCenter);
    DrawEnvironmentFade(state, cmd);

    vkCmdEndRenderPass(cmd);
}

// Direct video layer path: the screen is drawn as a transparent hole and the picture comes from the layers submitted
// behind the projection layer. Environment, overlays and fade are drawn as in RecordVideoFlat. It serves Flat2D and
// flat SBS/OU alike, since the hole does not depend on the stereo layout. A sphere surrounds the viewer and draws no
// environment, so the whole eye buffer is the hole and only the overlays remain. A photo's hole is drawn as
// RecordPhotoFrame draws the photo: always on the flat quad, without the ambient halo or the scrub preview.
void RecordVideoHole(
    AppState& state, VkCommandBuffer cmd, VkFramebuffer framebuffer, VkExtent2D extent,
    const Mat4& mvp, const Mat4& proj, const Mat4& view, XrVector3f headCenter,
    XrVector3f eyePos, int eye, bool sphereMode, bool photo) {
    RecordSecondScreenAcquire(state, cmd);
    std::array<VkClearValue, 2> clearValues{};
    clearValues[0].color = {{0.0f, 0.0f, 0.0f, sphereMode ? 0.0f : PassthroughEnvAlpha(state)}};
    clearValues[1].depthStencil = {1.0f, 0};

    VkRenderPassBeginInfo renderPassBegin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    renderPassBegin.renderPass = state.renderPass;
    renderPassBegin.framebuffer = framebuffer;
    renderPassBegin.renderArea.offset = {0, 0};
    renderPassBegin.renderArea.extent = extent;
    renderPassBegin.clearValueCount = static_cast<uint32_t>(clearValues.size());
    renderPassBegin.pClearValues = clearValues.data();
    vkCmdBeginRenderPass(cmd, &renderPassBegin, VK_SUBPASS_CONTENTS_INLINE);

    VkViewport viewport{};
    viewport.width = static_cast<float>(extent.width);
    viewport.height = static_cast<float>(extent.height);
    viewport.minDepth = 0.0f;
    viewport.maxDepth = 1.0f;
    vkCmdSetViewport(cmd, 0, 1, &viewport);

    VkRect2D scissor{{0, 0}, extent};
    vkCmdSetScissor(cmd, 0, 1, &scissor);

    if (!sphereMode) {
        DrawEnvironmentIfLoaded(state, cmd, proj, view, headCenter, eyePos, eye);
        if (!photo) {
            DrawAmbientHalo(state, cmd, proj, view, headCenter);
        }

        const bool isCurved = !photo && (state.screenCurvature > 1e-4f);
        VkBuffer targetVb = isCurved ? state.curvedVideoVertexBuffer : state.videoVertexBuffer;
        const uint32_t vertexCount = isCurved ? state.curvedVideoVertexCount : 4;

        VkDeviceSize offset = 0;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, state.videoLayer.holePipeline);
        vkCmdBindVertexBuffers(cmd, 0, 1, &targetVb, &offset);
        QuadPushConstants holePush{};
        holePush.mvp = mvp;
        vkCmdPushConstants(cmd, state.pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(holePush), &holePush);
        vkCmdDraw(cmd, vertexCount, 1, 0, 0);
        CountDrawCall(vertexCount);
        DrawSecondScreen(state, cmd);

        // holePipeline writes depth (depthWriteEnable = VK_TRUE), so Early-Z preserves the video hole.
        DrawSkyboxIfLoaded(state, cmd, proj, view);
        DrawParticlesIfEnabled(state, cmd, proj, view, headCenter);

        // Scrub preview over the hole, same transform as the screen.
        if (!photo && g_scrubOverlayVisible.load() && state.scrubOverlayReady) {
            VkDeviceSize ovOffset = 0;
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, state.uiPipeline);
            vkCmdBindVertexBuffers(cmd, 0, 1, &targetVb, &ovOffset);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                state.uiPipelineLayout, 0, 1, &state.scrubOverlayDescriptorSet, 0, nullptr);
            UiPushConstants ovpc{};
            ovpc.mvp = mvp;
            ovpc.alpha = 1.0f;
            vkCmdPushConstants(cmd, state.uiPipelineLayout,
                VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(ovpc), &ovpc);
            vkCmdDraw(cmd, vertexCount, 1, 0, 0);
            CountDrawCall(vertexCount);
        }
    }

    DrawUiQuads(state, cmd, proj, view, headCenter);
    DrawEnvironmentFade(state, cmd);

    vkCmdEndRenderPass(cmd);
}

// Estagio 5: grava o frame de video Estereo (SBS/OU) ou Esfera (360/180)
void RecordStereoFrame(
    AppState& state, VkCommandBuffer cmd, VkFramebuffer fb, VkExtent2D extent,
    const Mat4& mvp, const Mat4& proj, const Mat4& view, XrVector3f headCenter,
    XrVector3f eyePos, bool sphereMode, const Mat4& sphereMvp, int eye, const StereoParams& sp) {
    RecordSecondScreenAcquire(state, cmd);
    // Barreira de pipeline para o frame de video externo
    VkImageMemoryBarrier imgBarrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    imgBarrier.srcAccessMask = VK_ACCESS_NONE;
    imgBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    imgBarrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    imgBarrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    imgBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
    imgBarrier.dstQueueFamilyIndex = state.vkQueueFamilyIndex;
    imgBarrier.image = state.activeVideoFrame->image;
    imgBarrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &imgBarrier);

    std::array<VkClearValue, 2> clearValues{};
    clearValues[0].color = {{0.0f, 0.0f, 0.0f, PassthroughEnvAlpha(state)}};
    clearValues[1].depthStencil = {1.0f, 0};

    VkRenderPassBeginInfo rpBegin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rpBegin.renderPass = state.renderPass;
    rpBegin.framebuffer = fb;
    rpBegin.renderArea.offset = {0, 0};
    rpBegin.renderArea.extent = extent;
    rpBegin.clearValueCount = static_cast<uint32_t>(clearValues.size());
    rpBegin.pClearValues = clearValues.data();
    vkCmdBeginRenderPass(cmd, &rpBegin, VK_SUBPASS_CONTENTS_INLINE);

    VkViewport vp{0, 0, (float)extent.width, (float)extent.height, 0.0f, 1.0f};
    vkCmdSetViewport(cmd, 0, 1, &vp);
    VkRect2D scissor{{0,0}, extent};
    vkCmdSetScissor(cmd, 0, 1, &scissor);

    const bool cubemapMode = IsCubemapMode(state.screenMode);
    if (!sphereMode && !cubemapMode) {
        DrawEnvironmentIfLoaded(state, cmd, proj, view, headCenter, eyePos, eye);
        DrawAmbientHalo(state, cmd, proj, view, headCenter);
    }

    VkPipeline targetPipeline = cubemapMode ? state.stereoCubemapPipeline
                              : (sphereMode ? state.stereoPipeline : state.stereoFlatPipeline);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, targetPipeline);

    StereoPushConstants spc{};
    spc.mvp            = sphereMode ? sphereMvp : mvp;
    CopyVideoCrop(state.videoCropUv, spc.videoCrop);
    spc.layoutBits     = EncodeStereoLayoutBits(sp.eyeIndex, sp.swapEyes, sp.stereoLayout, sp.cubemapLayout,
                                                sp.projectionType);
    spc.polar180       = sp.polar180;
    spc.sharpness      = state.upscalingSharpness;
    spc.hdrLuminance   = get_hdr_luminance();
    spc.isHdr          = state.isHdr;
    // Texel size of the whole buffer, as in RecordVideoFlat.
    const VideoFrame* frame = state.activeVideoFrame;
    float vw = (frame != nullptr && frame->width > 0) ? static_cast<float>(frame->width) : 3840.0f;
    float vh = (frame != nullptr && frame->height > 0) ? static_cast<float>(frame->height) : 1920.0f;
    spc.texelWidth     = 1.0f / vw;
    spc.texelHeight    = 1.0f / vh;
    const int rawChromaMode = static_cast<int>(get_chroma_key_enabled());
    // Modos estéreo compatíveis com DeoVR Packed Alpha (SBS em 180, Fisheye 190 ou Flat SBS).
    const bool allowPackedAlpha = (state.screenMode == ScreenMode::Vr180SBS ||
                                   state.screenMode == ScreenMode::Fisheye190SBS ||
                                   state.screenMode == ScreenMode::SBS ||
                                   state.screenMode == ScreenMode::SBSHalf);
    if (!state.passthroughActive) {
        // Sem passthrough ativo: NUNCA executa Chroma Key ou Packed Alpha (fundo 100% opaco).
        spc.chromaKeyEnabled = 0;
    } else if (rawChromaMode == 2 && !allowPackedAlpha) {
        // Packed Alpha só é válido para projeções Side-By-Side (VR180 SBS, Fisheye 190 SBS ou Flat SBS).
        // Modos 360° (mono ou SBS), OU e Cubemap NÃO possuem máscaras embutidas de Packed Alpha;
        // executar o desempacotador neles geraria artefatos severos (cruz preta e distorção).
        spc.chromaKeyEnabled = 0;
    } else {
        spc.chromaKeyEnabled = rawChromaMode;
    }
    spc.chromaColorRgb = get_chroma_key_color();
    spc.chromaSimilarity = get_chroma_key_similarity();
    spc.chromaSmoothness = get_chroma_key_smoothness();
    spc.colorTemperature = get_night_mode_enabled() ? -3000.0f : get_color_temperature();
    vkCmdPushConstants(cmd, state.stereoPipelineLayout,
        VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
        0, sizeof(spc), &spc);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
        state.stereoPipelineLayout, 0, 1,
        &state.activeVideoFrame->descriptorSet, 0, nullptr);

    const bool isFisheye = IsFisheyeMode(state.screenMode);
    if (sphereMode) {
        VkDeviceSize offset = 0;
        if (isFisheye && state.fisheyeVertexBuffer != VK_NULL_HANDLE) {
            vkCmdBindVertexBuffers(cmd, 0, 1, &state.fisheyeVertexBuffer, &offset);
            vkCmdBindIndexBuffer(cmd, state.fisheyeIndexBuffer, 0, VK_INDEX_TYPE_UINT32);
            vkCmdDrawIndexed(cmd, state.fisheyeIndexCount, 1, 0, 0, 0);
            CountDrawCallIndexed(state.fisheyeIndexCount);
        } else {
            vkCmdBindVertexBuffers(cmd, 0, 1, &state.sphereVertexBuffer, &offset);
            vkCmdBindIndexBuffer(cmd, state.sphereIndexBuffer, 0, VK_INDEX_TYPE_UINT32);
            vkCmdDrawIndexed(cmd, state.sphereIndexCount, 1, 0, 0, 0);
            CountDrawCallIndexed(state.sphereIndexCount);
        }
    } else {
        const bool isCurved = (state.screenCurvature > 1e-4f);
        VkBuffer targetVb = isCurved ? state.curvedVideoVertexBuffer : state.videoVertexBuffer;
        uint32_t vertexCount = isCurved ? state.curvedVideoVertexCount : 4;

        VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &targetVb, &offset);
        vkCmdDraw(cmd, vertexCount, 1, 0, 0);
        CountDrawCall(vertexCount);
        DrawSecondScreen(state, cmd);

        if (!cubemapMode) {
            DrawSkyboxIfLoaded(state, cmd, proj, view);
            DrawParticlesIfEnabled(state, cmd, proj, view, headCenter);
        }

        if (g_scrubOverlayVisible.load() && state.scrubOverlayReady) {
            VkDeviceSize ovOffset = 0;
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, state.uiPipeline);
            vkCmdBindVertexBuffers(cmd, 0, 1, &targetVb, &ovOffset);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                state.uiPipelineLayout, 0, 1, &state.scrubOverlayDescriptorSet, 0, nullptr);
            UiPushConstants ovpc{};
            ovpc.mvp = mvp;
            ovpc.alpha = 1.0f;
            vkCmdPushConstants(cmd, state.uiPipelineLayout,
                VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(ovpc), &ovpc);
            vkCmdDraw(cmd, vertexCount, 1, 0, 0);
            CountDrawCall(vertexCount);
        }
    }

    DrawUiQuads(state, cmd, proj, view, headCenter);
    DrawEnvironmentFade(state, cmd);

    vkCmdEndRenderPass(cmd);
}

// Fase 0.3 Seção 8: Renderiza foto estática (360 na esfera ou Flat/SBS/OU no quad)
void RecordPhotoFrame(
    AppState& state, VkCommandBuffer cmd, VkFramebuffer fb, VkExtent2D extent,
    const Mat4& mvp, const Mat4& proj, const Mat4& view, XrVector3f headCenter,
    XrVector3f eyePos, bool sphereMode, int eye, const StereoParams& sp) {

    std::array<VkClearValue, 2> clearValues{};
    clearValues[0].color = {{0.0f, 0.0f, 0.0f, PassthroughEnvAlpha(state)}};
    clearValues[1].depthStencil = {1.0f, 0};

    VkRenderPassBeginInfo rpBegin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rpBegin.renderPass = state.renderPass;
    rpBegin.framebuffer = fb;
    rpBegin.renderArea.offset = {0, 0};
    rpBegin.renderArea.extent = extent;
    rpBegin.clearValueCount = static_cast<uint32_t>(clearValues.size());
    rpBegin.pClearValues = clearValues.data();
    vkCmdBeginRenderPass(cmd, &rpBegin, VK_SUBPASS_CONTENTS_INLINE);

    VkViewport vp{0, 0, (float)extent.width, (float)extent.height, 0.0f, 1.0f};
    vkCmdSetViewport(cmd, 0, 1, &vp);
    VkRect2D scissor{{0,0}, extent};
    vkCmdSetScissor(cmd, 0, 1, &scissor);

    if (!sphereMode) {
        DrawEnvironmentIfLoaded(state, cmd, proj, view, headCenter, eyePos, eye);
    }

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
        sphereMode ? state.photoStereoPipeline : state.photoStereoFlatPipeline);

    StereoPushConstants spc{};
    spc.mvp          = mvp;
    spc.layoutBits     = EncodeStereoLayoutBits(sp.eyeIndex, sp.swapEyes, sp.stereoLayout, sp.cubemapLayout,
                                                sp.projectionType);
    spc.polar180       = sp.polar180;
    spc.sharpness      = 0.0f;
    spc.hdrLuminance   = 1.0f;
    // Sem decode HDR de foto estatica — sempre SDR.
    spc.isHdr          = 0;
    spc.texelWidth     = 1.0f / static_cast<float>(state.photoTexWidth);
    spc.texelHeight    = 1.0f / static_cast<float>(state.photoTexHeight);
    const int rawChromaMode = static_cast<int>(get_chroma_key_enabled());
    const bool allowPackedAlpha = (state.screenMode == ScreenMode::Vr180SBS ||
                                   state.screenMode == ScreenMode::Fisheye190SBS ||
                                   state.screenMode == ScreenMode::SBS ||
                                   state.screenMode == ScreenMode::SBSHalf);
    if (!state.passthroughActive) {
        spc.chromaKeyEnabled = 0;
    } else if (rawChromaMode == 2 && !allowPackedAlpha) {
        spc.chromaKeyEnabled = 0;
    } else {
        spc.chromaKeyEnabled = rawChromaMode;
    }
    spc.chromaColorRgb = get_chroma_key_color();
    spc.chromaSimilarity = get_chroma_key_similarity();
    spc.chromaSmoothness = get_chroma_key_smoothness();
    spc.colorTemperature = 6500.0f;
    vkCmdPushConstants(cmd, state.photoPipelineLayout,
        VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
        0, sizeof(spc), &spc);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
        state.photoPipelineLayout, 0, 1,
        &state.photoDescriptorSet, 0, nullptr);

    const bool isFisheye = IsFisheyeMode(state.photoScreenMode);
    if (sphereMode) {
        VkDeviceSize offset = 0;
        if (isFisheye && state.fisheyeVertexBuffer != VK_NULL_HANDLE) {
            vkCmdBindVertexBuffers(cmd, 0, 1, &state.fisheyeVertexBuffer, &offset);
            vkCmdBindIndexBuffer(cmd, state.fisheyeIndexBuffer, 0, VK_INDEX_TYPE_UINT32);
            vkCmdDrawIndexed(cmd, state.fisheyeIndexCount, 1, 0, 0, 0);
            CountDrawCallIndexed(state.fisheyeIndexCount);
        } else {
            vkCmdBindVertexBuffers(cmd, 0, 1, &state.sphereVertexBuffer, &offset);
            vkCmdBindIndexBuffer(cmd, state.sphereIndexBuffer, 0, VK_INDEX_TYPE_UINT32);
            vkCmdDrawIndexed(cmd, state.sphereIndexCount, 1, 0, 0, 0);
            CountDrawCallIndexed(state.sphereIndexCount);
        }
    } else {
        VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &state.videoVertexBuffer, &offset);
        vkCmdDraw(cmd, 4, 1, 0, 0);
        CountDrawCall(4);
        DrawSkyboxIfLoaded(state, cmd, proj, view);
        DrawParticlesIfEnabled(state, cmd, proj, view, headCenter);
    }

    DrawUiQuads(state, cmd, proj, view, headCenter);
    DrawEnvironmentFade(state, cmd);

    vkCmdEndRenderPass(cmd);
}

// Ver comentario no campo AppState.videoGapHistory — compara cada gap novo
// contra a media RECENTE (nao um limiar fixo) porque um video de 24fps tem
// gaps ~41ms normalmente (nao e judder), enquanto o mesmo valor seria uma
// anomalia clara num video de 60fps.
void PushVideoGapSample(AppState& state, float gapMs) {
    if (gapMs <= 0.0f) return;

    if (state.videoGapHistoryCount >= 5) {
        float prevAvg = 0.0f;
        for (int i = 0; i < state.videoGapHistoryCount; i++) prevAvg += state.videoGapHistory[i];
        prevAvg /= state.videoGapHistoryCount;
        if (gapMs > prevAvg * 2.0f && gapMs > prevAvg + 20.0f) {
            LOGW("Video: judder — frame ficou %.0fms na tela (media recente %.0fms)", gapMs, prevAvg);
        }
    }

    state.videoGapHistory[state.videoGapHistoryIndex] = gapMs;
    state.videoGapHistoryIndex = (state.videoGapHistoryIndex + 1) % AppState::kVideoGapHistorySize;
    if (state.videoGapHistoryCount < AppState::kVideoGapHistorySize) state.videoGapHistoryCount++;

    float sum = 0.0f, minV = 1e9f, maxV = 0.0f;
    for (int i = 0; i < state.videoGapHistoryCount; i++) {
        float v = state.videoGapHistory[i];
        sum += v;
        minV = std::min(minV, v);
        maxV = std::max(maxV, v);
    }
    float avg = sum / state.videoGapHistoryCount;
    state.videoFps = (avg > 0.0f) ? (1000.0f / avg) : 0.0f;
    state.videoJitterMs = maxV - minV;
}

// Updates virtual screen dimensions dynamically according to the decoded video frame's
// native aspect ratio and anamorphic stereoscopic format, fitting proportionally within
// the environment's base bounds (fit bounds).
void ApplyDynamicAspectRatio(AppState& state) {
    if (state.videoWidth == 0 || state.videoHeight == 0) {
        return;
    }
    ScreenMode currentMode = state.screenMode;
    const uint64_t sarPacked = get_video_sample_aspect_ratio();
    if (state.videoWidth == state.lastAspectVideoWidth &&
        state.videoHeight == state.lastAspectVideoHeight &&
        currentMode == state.lastAspectScreenMode &&
        sarPacked == state.lastAspectSarPacked) {
        return;
    }

    state.lastAspectVideoWidth = state.videoWidth;
    state.lastAspectVideoHeight = state.videoHeight;
    state.lastAspectScreenMode = currentMode;
    state.lastAspectSarPacked = sarPacked;
    state.videoSar = vrplayer::UnpackSampleAspectRatio(sarPacked);

    const float aspect = VideoContentAspect(state);
    const vrplayer::ScreenScale fit = vrplayer::ComputeFitBounds(
        aspect, state.baseScaleX, state.baseScaleY);

    state.defaultScreenScaleX = fit.x;
    state.defaultScreenScaleY = fit.y;

    const vrplayer::ScreenScale shown = ComputeScreenFit(state, aspect);
    state.screenScaleX = shown.x;
    state.screenScaleY = shown.y;

    LOGI("Dynamic Aspect Ratio: video %ux%u mode %s -> aspect %.3f (scale=%.3fx%.3f, default=%.3fx%.3f)",
         state.videoWidth, state.videoHeight, ScreenModeName(currentMode), aspect,
         state.screenScaleX, state.screenScaleY, state.defaultScreenScaleX, state.defaultScreenScaleY);
}

// Takes the active frame's visible area from the bridge's packed crop. Logged on change only: it changes with the
// decoder's output format, not per frame.
static void ApplyVideoCrop(AppState& state, const VideoFrame& frame, uint64_t packedCrop) {
    const vrplayer::VideoCropRect crop = vrplayer::UnpackVideoCrop(packedCrop, frame.width, frame.height);
    const vrplayer::VideoCropUv uv = vrplayer::ComputeVideoCropUv(crop, frame.width, frame.height);
    if (crop != state.videoCrop || uv != state.videoCropUv) {
        LOGI("Video crop: buffer %ux%u visible %ux%u at (%u,%u) -> push constant videoCrop offset=(%.5f,%.5f) "
             "scale=(%.5f,%.5f)",
             frame.width, frame.height, crop.Width(), crop.Height(), crop.left, crop.top, uv.offsetU, uv.offsetV,
             uv.scaleU, uv.scaleV);
    }
    state.videoCrop = crop;
    state.videoCropUv = uv;
    state.videoWidth = crop.Width();
    state.videoHeight = crop.Height();
}

// Estagio 3: atualiza o frame de video ativo a partir do bridge Rust.
// Chamado uma vez por loop de frame, antes de RenderFrame.
// Equivale ao bloco vr_player_app.cpp:1354-1400 (m_eglImageCache).
void UpdateVideoFrame(AppState& state) {
    bool stopRequested = g_stopVideoRequested.exchange(false);
    bool newSessionRequested = g_newVideoSessionRequested.exchange(false);
    if (stopRequested || newSessionRequested) {
        LOGI("Video: %s — clearing active frame and Vulkan cache",
             stopRequested ? "stop requested" : "new video session started");
        state.activeVideoFrame = nullptr;
        state.lastVideoBuffer = nullptr;
        InvalidateVideoLayerImages(state);
        state.msSinceLastVideoFrame = 0.0f;
        state.videoStallLogged = false;
        state.videoGapHistoryCount = 0;
        state.videoFps = 0.0f;
        state.videoJitterMs = 0.0f;
        state.controlsAlpha = 0.0f;
        state.controlsIdleTime = kUiAutoHideSeconds;
        ClearVideoImageCache(state);
        state.lastAspectVideoWidth = 0;
        state.lastAspectVideoHeight = 0;
        state.videoCrop = {};
        state.videoCropUv = {};
        if (newSessionRequested) {
            state.hasActiveMedia = true;
            state.mediaStoppedExplicitly = false;
            state.stutterCount = 0;
            state.freezeCount = 0;
            state.videoStallCount = 0;
            std::fill(std::begin(state.frameTimeHistogram), std::end(state.frameTimeHistogram), 0u);
        } else if (stopRequested) {
            state.hasActiveMedia = false;
            state.mediaStoppedExplicitly = true;
            state.isScreenGrabbed = false;
            state.isHoveringScreen = false;
            state.videoWidth = 0;
            state.videoHeight = 0;
            const auto fit = vrplayer::ComputeFitBounds(
                vrplayer::kDefaultAspectRatio, state.baseScaleX, state.baseScaleY);
            const auto shown = ComputeScreenFit(state, vrplayer::kDefaultAspectRatio);
            state.screenScaleX = shown.x;
            state.screenScaleY = shown.y;
            state.defaultScreenScaleX = fit.x;
            state.defaultScreenScaleY = fit.y;
            g_requestUiPanelVisible.store(true);
            return;
        }
    }

    ScreenMode currentMode = static_cast<ScreenMode>(get_3d_mode());
    if (currentMode != state.screenMode) {
        StereoParams spLog = GetStereoParams(currentMode, 0);
        LOGI("Video: ScreenMode -> %s (stereoLayout=%d, polar180=%d, swapEyes=%d, cubemapLayout=%d, projectionType=%d)",
             ScreenModeName(currentMode), spLog.stereoLayout, spLog.polar180 & 0xFF, spLog.swapEyes, spLog.cubemapLayout, spLog.projectionType);
        state.screenMode = currentMode;
        ApplyDynamicAspectRatio(state);
    }

    uint64_t packedCrop = 0;
    AHardwareBuffer* buffer = get_current_video_frame_with_crop(&packedCrop);
    if (state.mediaStoppedExplicitly) {
        if (buffer == nullptr) {
            state.mediaStoppedExplicitly = false;
        }
        return;
    }
    if (buffer != nullptr && !state.hasActiveMedia) {
        state.hasActiveMedia = true;
    }

    if (buffer == nullptr) {
        // Sem frame: NAO limpa state.activeVideoFrame — mantem o ultimo
        // frame decodificado na tela em vez de cair pro fallback quad
        // solido enquanto a proxima sessao (load/seek) carrega, que pode
        // levar segundos em rede, especialmente SFTP (T-seek-ux, paridade
        // com o caminho GLES). Seguro: `state.activeVideoFrame` e um
        // ponteiro pra dentro de `state.videoImageCache`
        // (std::unordered_map), que NUNCA invalida ponteiros/referencias
        // de elementos nao apagados, mesmo com insercao/rehash. E a
        // evicao LRU em GetOrImportVideoFrame so apaga a entrada com o
        // MENOR lastUsedFrame — a entrada ativa sempre tem o lastUsedFrame
        // mais recente do cache neste momento (foi a ultima usada antes do
        // buffer virar null), entao nao e candidata a evicao enquanto
        // ainda for a exibida.
        if (state.lastVideoBuffer != nullptr) {
            state.lastVideoBuffer = nullptr;
            state.msSinceLastVideoFrame = 0.0f;
            state.videoStallLogged = false;
            state.videoGapHistoryCount = 0; // nao misturar cadencia do video anterior com o proximo
            state.videoFps = 0.0f;
            state.videoJitterMs = 0.0f;
            LOGI("Video: sem frame disponivel, mantendo ultimo frame na tela ate a proxima sessao produzir um novo");
        }
        return;
    }

    if (buffer == state.lastVideoBuffer) {
        // Mesmo buffer do frame anterior: reusar sem reimportar
        return;
    }

    // So loga a transicao null->frame (video comecou a produzir frames),
    // nao toda troca de buffer entre frames decodificados (acontece a cada
    // frame durante playback normal — logaria a 30-60fps sem info nova).
    if (state.lastVideoBuffer == nullptr) {
        LOGI("Video: comecou a produzir frames (1o AHardwareBuffer recebido)");
    } else {
        // So conta como amostra de cadencia se ja havia um frame antes (nao
        // a latencia de startup do 1o frame, categoria diferente).
        PushVideoGapSample(state, state.msSinceLastVideoFrame);

        // D-02: `videoStallLogged` so fica true se o gap que está terminando agora
        // excedeu kVideoStallThresholdMs em algum momento (ver populate do log em
        // RenderFrame) — ou seja, um episodio de stall de verdade acabou de se resolver.
        if (state.videoStallLogged) {
            state.videoStallCount++;
        }
    }

    state.lastVideoBuffer = buffer;
    state.videoFrameSerial++;
    state.msSinceLastVideoFrame = 0.0f;
    state.videoStallLogged = false;
    state.activeVideoFrame = GetOrImportVideoFrame(state, buffer);
    if (state.activeVideoFrame == nullptr) {
        LOGE("Video: GetOrImportVideoFrame falhou para o buffer %p — frame sera ignorado (fallback quad solido)", (void*)buffer);
    } else {
        // The content aspect ratio is the visible area's, times the stream's sample aspect ratio.
        ApplyVideoCrop(state, *state.activeVideoFrame, packedCrop);
        ApplyDynamicAspectRatio(state);
    }
}

// Logs the number of open screens and live video decoders whenever either changes. This is the headless check
// that closing the second screen released its MediaCodec (docs/DEBUGGING.md); the decoder count is a lock-free
// read, safe every frame.
static void LogMultiScreenState(AppState& state) {
    SecondScreenState& second = state.second;
    const int screens = (state.hasActiveMedia ? 1 : 0) + (second.screen.IsOpen() ? 1 : 0);
    const uint32_t liveDecoders = get_live_playback_session_count();
    if (screens == second.loggedScreens && liveDecoders == second.loggedLiveDecoders) {
        return;
    }
    second.loggedScreens = screens;
    second.loggedLiveDecoders = liveDecoders;
    LOGI("MultiScreen: screens=%d liveDecoders=%u secondHandle=%d", screens, liveDecoders,
         second.screen.IsOpen() ? static_cast<int>(second.screen.handle) : -1);
}

// Logs once per second how many new frames of the second screen's own video were imported (#49). Render frames that
// reuse the last video frame do not count.
static void LogSecondScreenCadence(SecondScreenState& second) {
    if (!g_debugStatsEnabled.load(std::memory_order_relaxed)) {
        second.cadenceWindowStart = {};
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (second.cadenceWindowStart != std::chrono::steady_clock::time_point{}) {
        const float elapsedSec = std::chrono::duration<float>(now - second.cadenceWindowStart).count();
        if (elapsedSec < 1.0f) {
            return;
        }
        LOGI("MultiScreen: second screen newFps=%.1f (%u new frames in %.2f s)",
             static_cast<float>(second.cadenceNewFrames) / elapsedSec, second.cadenceNewFrames, elapsedSec);
    }
    second.cadenceWindowStart = now;
    second.cadenceNewFrames = 0;
}

// Second-screen counterpart of UpdateVideoFrame: picks up open/close from the JNI thread, then imports the newest
// frame of its player handle. Always a flat 2D quad: the 3D mode and quality controller stay the main video's, while
// the HDR transfer is the second source's own.
void UpdateSecondScreenFrame(AppState& state) {
    SecondScreenState& second = state.second;
    const uint32_t generation = g_secondScreenGeneration.load();
    if (generation != second.generation) {
        second.generation = generation;
        second.cadenceWindowStart = {};
        ReleaseSecondScreenFrames(state);
        const uint32_t handle = g_secondScreenHandle.load();
        if (state.isScreenGrabbed && state.grabbedScreen == vrplayer::kSecondScreenIndex) {
            state.isScreenGrabbed = false;
        }
        state.isHoveringSecondScreen = false;
        const bool wasOpen = second.screen.IsOpen();
        second.screen.handle = handle;
        if (second.screen.IsOpen() && !wasOpen) {
            PlaceSecondScreenBesideMain(state);
        }
        if (wasOpen || second.screen.IsOpen()) {
            LOGI("Second screen: %s (handle=%d)", second.screen.IsOpen() ? "source started" : "closed",
                 second.screen.IsOpen() ? static_cast<int>(handle) : -1);
        }
    }
    LogMultiScreenState(state);
    if (!second.screen.IsOpen()) {
        return;
    }
    LogSecondScreenCadence(second);
    if (!second.unavailableNotified && playback_handle_load_failed(second.screen.handle) != 0) {
        second.unavailableNotified = true;
        LOGE("Second screen: source failed to load — asking the app to close it");
        NotifySecondScreenUnavailable(state, SecondScreenUnavailableReason::LoadFailed);
        return;
    }

    uint64_t packedCrop = 0;
    AHardwareBuffer* buffer = get_current_video_frame_with_crop_handle(second.screen.handle, &packedCrop);
    // A null buffer keeps the last frame on screen, as UpdateVideoFrame does for the main video.
    if (buffer == nullptr || buffer == second.lastVideoBuffer) {
        return;
    }
    second.lastVideoBuffer = buffer;
    // The main video owns the YCbCr conversion; the second screen may set it only while there is none yet.
    VideoFrame* frame =
        GetOrImportVideoFrame(state, buffer, second.imageCache, second.frameCacheClock, !state.hasYcbcrKey);
    if (frame == nullptr) {
        if (!second.unavailableNotified) {
            second.unavailableNotified = true;
            LOGE("Second screen: frame not imported (decoder output format differs from the main video's, or the "
                 "import failed) — asking the app to close it");
            NotifySecondScreenUnavailable(state, SecondScreenUnavailableReason::FormatMismatch);
        }
        return;
    }
    second.activeVideoFrame = frame;
    second.cadenceNewFrames++;
    second.isHdr = static_cast<int>(get_video_is_hdr_handle(second.screen.handle));

    const vrplayer::VideoCropRect crop = vrplayer::UnpackVideoCrop(packedCrop, frame->width, frame->height);
    second.videoCropUv = vrplayer::ComputeVideoCropUv(crop, frame->width, frame->height);
    const float aspect = vrplayer::CalculateContentAspectRatio(
        crop.Width(), crop.Height(), ScreenMode::Flat2D,
        vrplayer::UnpackSampleAspectRatio(get_video_sample_aspect_ratio_handle(second.screen.handle)));
    if (aspect != second.contentAspect) {
        second.contentAspect = aspect;
        second.screen.scale = vrplayer::ComputeUserBoundFit(aspect, second.screen.boundWidth);
        LOGI("Second screen: video %ux%u -> aspect %.3f (scale=%.3fx%.3f)", crop.Width(), crop.Height(), aspect,
             second.screen.scale.x, second.screen.scale.y);
    }
}

// Logs once per second the head pose the runtime reports in localSpace, without the SET_CAMERA_OFFSET offset, and the
// main screen's centre in the same space (#42, docs/DEBUGGING.md). Per the OpenXR spec, a valid pose without the
// TRACKED bit is inferred or last known: position reads "inferred" when the headset falls back to 3DoF.
static void LogHeadPose(AppState& state, XrTime now, XrViewStateFlags flags, const XrVector3f& headCenter,
                        const XrQuaternionf& headOrientation) {
    if (now - state.lastHeadPoseLogTime < 1000000000LL) {
        return;
    }
    state.lastHeadPoseLogTime = now;
    constexpr XrViewStateFlags kValid = XR_VIEW_STATE_POSITION_VALID_BIT | XR_VIEW_STATE_ORIENTATION_VALID_BIT;
    if ((flags & kValid) != kValid) {
        LOGI("HeadPose: invalid (viewStateFlags=0x%llx)", static_cast<unsigned long long>(flags));
        return;
    }
    const XrVector3f ypr = YawPitchRollFromMat4(Mat4FromXrPose({headOrientation, {0.0f, 0.0f, 0.0f}}));
    const XrVector3f screen = ComputeSceneTransforms(state, headCenter).screenCenter;
    LOGI("HeadPose: pos=(%.4f, %.4f, %.4f) m yaw=%.2f pitch=%.2f roll=%.2f deg position=%s orientation=%s "
         "screen=(%.4f, %.4f, %.4f) m",
         headCenter.x, headCenter.y, headCenter.z, ypr.x * vrplayer::kRadToDeg, ypr.y * vrplayer::kRadToDeg,
         ypr.z * vrplayer::kRadToDeg, (flags & XR_VIEW_STATE_POSITION_TRACKED_BIT) != 0 ? "tracked" : "inferred",
         (flags & XR_VIEW_STATE_ORIENTATION_TRACKED_BIT) != 0 ? "tracked" : "inferred", screen.x, screen.y, screen.z);
}

// Captura de frame no Vulkan (N4): readback da VkImage do swapchain para PPM.
static void CaptureFramePpm(AppState& state, VkImage srcImage, uint32_t width, uint32_t height, int eye) {
    std::string basePath;
    {
        std::lock_guard<std::mutex> lock(g_capturePathMutex);
        basePath = g_capturePath;
    }
    if (basePath.empty()) return;

    VkDeviceSize bufSize = static_cast<VkDeviceSize>(width) * height * 4;
    VkBuffer stagingBuf = VK_NULL_HANDLE;
    VkDeviceMemory stagingMem = VK_NULL_HANDLE;

    VkBufferCreateInfo bufInfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bufInfo.size = bufSize;
    bufInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VKR(vkCreateBuffer(state.vkDevice, &bufInfo, nullptr, &stagingBuf));

    VkMemoryRequirements memReqs;
    vkGetBufferMemoryRequirements(state.vkDevice, stagingBuf, &memReqs);
    VkPhysicalDeviceMemoryProperties memProps;
    vkGetPhysicalDeviceMemoryProperties(state.vkPhysicalDevice, &memProps);
    uint32_t memTypeIdx = UINT32_MAX;
    const auto hostVisible = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
        if ((memReqs.memoryTypeBits & (1u << i)) &&
            ((memProps.memoryTypes[i].propertyFlags & hostVisible) == hostVisible)) {
            memTypeIdx = i;
            break;
        }
    }
    if (memTypeIdx == UINT32_MAX) {
        vkDestroyBuffer(state.vkDevice, stagingBuf, nullptr);
        LOGE("CaptureFramePpm: host-visible memory type nao encontrada");
        return;
    }

    VkMemoryAllocateInfo allocInfo{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocInfo.allocationSize = memReqs.size;
    allocInfo.memoryTypeIndex = memTypeIdx;
    VKR(vkAllocateMemory(state.vkDevice, &allocInfo, nullptr, &stagingMem));
    VKR(vkBindBufferMemory(state.vkDevice, stagingBuf, stagingMem, 0));

    VkCommandBufferAllocateInfo cbAlloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbAlloc.commandPool = state.vkCommandPool;
    cbAlloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbAlloc.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VKR(vkAllocateCommandBuffers(state.vkDevice, &cbAlloc, &cmd));

    VkCommandBufferBeginInfo beginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VKR(vkBeginCommandBuffer(cmd, &beginInfo));

    VkImageMemoryBarrier barrierToSrc{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrierToSrc.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    barrierToSrc.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barrierToSrc.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    barrierToSrc.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrierToSrc.image = srcImage;
    barrierToSrc.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrierToSrc);

    VkBufferImageCopy region{};
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.layerCount = 1;
    region.imageExtent = {width, height, 1};
    vkCmdCopyImageToBuffer(cmd, srcImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, stagingBuf, 1, &region);

    VkImageMemoryBarrier barrierBack{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrierBack.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barrierBack.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    barrierBack.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrierBack.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    barrierBack.image = srcImage;
    barrierBack.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrierBack);

    VKR(vkEndCommandBuffer(cmd));

    VkSubmitInfo submitInfo{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &cmd;
    VKR(vkQueueSubmit(state.vkQueue, 1, &submitInfo, VK_NULL_HANDLE));
    VKR(vkQueueWaitIdle(state.vkQueue));
    vkFreeCommandBuffers(state.vkDevice, state.vkCommandPool, 1, &cmd);

    void* mapped = nullptr;
    VKR(vkMapMemory(state.vkDevice, stagingMem, 0, bufSize, 0, &mapped));
    if (mapped) {
        const uint8_t* pixels = static_cast<const uint8_t*>(mapped);
        std::string path = basePath + (eye == 0 ? ".left.ppm" : ".right.ppm");
        std::string tmpPath = path + ".tmp";
        FILE* f = fopen(tmpPath.c_str(), "wb");
        if (f) {
            fprintf(f, "P6\n%u %u\n255\n", width, height);
            std::vector<uint8_t> rowBuffer(width * 3);
            for (uint32_t y = 0; y < height; y++) {
                const uint8_t* srcRow = &pixels[(size_t)(y * width) * 4];
                for (uint32_t x = 0; x < width; x++) {
                    rowBuffer[x * 3 + 0] = srcRow[x * 4 + 0];
                    rowBuffer[x * 3 + 1] = srcRow[x * 4 + 1];
                    rowBuffer[x * 3 + 2] = srcRow[x * 4 + 2];
                }
                fwrite(rowBuffer.data(), 1, rowBuffer.size(), f);
            }
            fclose(f);
            rename(tmpPath.c_str(), path.c_str());
            LOGI("CaptureFramePpm: frame capturado em %s (%ux%u)", path.c_str(), width, height);
        } else {
            LOGE("CaptureFramePpm: falha ao abrir %s para escrita", tmpPath.c_str());
        }
        vkUnmapMemory(state.vkDevice, stagingMem);
    }

    vkDestroyBuffer(state.vkDevice, stagingBuf, nullptr);
    vkFreeMemory(state.vkDevice, stagingMem, nullptr);

    if (eye == 1) {
        g_captureRequested.store(false);
    }
}

void PollAndroidEvents(AppState& state);
void PollXrEvents(AppState& state);

void RenderFrame(AppState& state) {
    // Sincronizacao de frames em voo (F1)
    // Timeout finito com re-bombeamento de eventos Android/OpenXR para evitar ANR
    // na main thread caso a GPU demore ou ocorra transicao de ciclo de vida.
    constexpr uint64_t kFenceTimeoutNs = 25'000'000ULL; // 25ms
    VkResult waitRes = VK_TIMEOUT;
    uint32_t waitAttempts = 0;
    while (waitRes == VK_TIMEOUT) {
        if (state.app->destroyRequested != 0 || state.requestExit || !state.sessionRunning) {
            return;
        }
        waitRes = vkWaitForFences(state.vkDevice, 1, &state.inFlightFences[state.currentFrameIndex], VK_TRUE, kFenceTimeoutNs);
        if (waitRes == VK_TIMEOUT) {
            PollAndroidEvents(state);
            PollXrEvents(state);
            waitAttempts++;
            if (waitAttempts % 40 == 0) { // a cada ~1s
                LOGW("RenderFrame: aguardando fence do frame %d ha %u ms...", state.currentFrameIndex, waitAttempts * 25);
            }
        }
    }

    if (waitRes != VK_SUCCESS) {
        LOGE("RenderFrame: vkWaitForFences falhou com codigo %d", waitRes);
        return;
    }

    // Coleta dos timestamps da execucao anterior deste slot (F0)
    if (state.timestampsPending[state.currentFrameIndex] && state.timestampPeriod > 0.0f) {
        state.timestampsPending[state.currentFrameIndex] = false;
        uint64_t timestamps[4] = {0, 0, 0, 0};
        VkResult qres = vkGetQueryPoolResults(
            state.vkDevice, state.queryPool,
            state.currentFrameIndex * 4, 4,
            sizeof(timestamps), timestamps, sizeof(uint64_t),
            VK_QUERY_RESULT_64_BIT);
        if (qres == VK_SUCCESS && timestamps[1] > timestamps[0]) {
            float eye0Ms = (timestamps[1] - timestamps[0]) * state.timestampPeriod * 1e-6f;
            float eye1Ms = (timestamps[3] > timestamps[2]) ? ((timestamps[3] - timestamps[2]) * state.timestampPeriod * 1e-6f) : 0.0f;
            state.lastGpuTimeMs = eye0Ms + eye1Ms;
            if (state.smoothedGpuTimeMs <= 0.0f) {
                state.smoothedGpuTimeMs = state.lastGpuTimeMs;
            } else {
                state.smoothedGpuTimeMs = state.smoothedGpuTimeMs * 0.9f + state.lastGpuTimeMs * 0.1f;
            }
        }
    }

    // vkResetFences movido para dentro de `if (shouldSubmitLayer)` antes de vkQueueSubmit
    // para evitar que frames pulados (shouldRender=false por doff/perda de visibilidade)
    // deixem as fences em estado permanentemente nao-sinalizado (deadlock).

    XrFrameWaitInfo waitFrameInfo{XR_TYPE_FRAME_WAIT_INFO};
    XrFrameState frameState{XR_TYPE_FRAME_STATE};
    OXR(xrWaitFrame(state.session, &waitFrameInfo, &frameState));
    state.predictedDisplayTimeSeconds = static_cast<double>(frameState.predictedDisplayTime) * 1e-9;

    // Metricas de performance baseadas no pacing real do compositor OpenXR
    if (state.lastPredictedDisplayTime > 0) {
        float frameMs = static_cast<float>(frameState.predictedDisplayTime - state.lastPredictedDisplayTime) * 1e-6f;
        state.lastFrameMs = frameMs;
        state.frameTimeHistogram[FrameTimeHistogramBucket(frameMs, state.displayRefreshRate)]++;
        ReportAdpfWorkDuration(state, frameMs); // F8: declara ao SO a duracao real deste frame
        if (frameMs > 0.0f) {
            float instFps = 1000.0f / frameMs;
            state.smoothedFps = (state.smoothedFps <= 0.0f)
                ? instFps : (state.smoothedFps * 0.9f + instFps * 0.1f);
            // P-06: cap contra a taxa real (nao 90 fixo) — acima de 90Hz (taxas estendidas do
            // Horizon OS >= v2.7) o cap fixo saturava errado, e abaixo de 90 (72Hz) mentia pra cima.
            if (state.smoothedFps > state.displayRefreshRate) {
                state.smoothedFps = state.displayRefreshRate;
            }
        }
        if (frameMs > kFreezeThresholdMs) {
            state.freezeCount++;
            LOGE("Video: FREEZE detectado — frame levou %.0fms", frameMs);
        } else if (frameMs > kStutterThresholdMs) {
            state.stutterCount++;
            LOGW("Video: stutter — frame levou %.1fms", frameMs);
        }

        // So acumula com o playback tocando: com o video pausado
        // (get_playback_is_playing() == 0) o decoder Rust legitimamente para de
        // produzir frames novos — isso NAO e um stall de decode/rede. Sem este
        // guard, qualquer pausa mais longa que kVideoStallThresholdMs virava um
        // falso positivo em videoStallCount/video_status ao retomar.
        if (get_playback_is_playing() != 0) {
            state.msSinceLastVideoFrame += frameMs;
            if (state.msSinceLastVideoFrame > kVideoStallThresholdMs) {
                state.videoFps = 0.0f;
                if (state.activeVideoFrame != nullptr && !state.videoStallLogged) {
                    state.videoStallLogged = true;
                    LOGW("Video: sem frame novo ha %.0fms (decode/rede travado)",
                        state.msSinceLastVideoFrame);
                }
            }
        }

        state.decodedFpsPollAccumMs += frameMs;
        if (state.decodedFpsPollAccumMs >= 1000.0f) {
            float pollSec = state.decodedFpsPollAccumMs / 1000.0f;
            if (pollSec < 0.001f) pollSec = 0.001f;

            uint64_t decodedCount = get_video_frames_decoded_count();
            state.decodedFps = (decodedCount >= state.lastDecodedFrameCount)
                ? ((decodedCount - state.lastDecodedFrameCount) / pollSec)
                : 0.0f;
            state.lastDecodedFrameCount = decodedCount;

            uint64_t outputCount = get_video_frames_output_count();
            state.outputFps = (outputCount >= state.lastOutputFrameCount)
                ? ((outputCount - state.lastOutputFrameCount) / pollSec)
                : 0.0f;
            state.lastOutputFrameCount = outputCount;

            uint64_t droppedCount = get_video_frames_dropped_count();
            state.droppedFps = (droppedCount >= state.lastDroppedFrameCount)
                ? ((droppedCount - state.lastDroppedFrameCount) / pollSec)
                : 0.0f;
            state.lastDroppedFrameCount = droppedCount;

            uint64_t netBytes = get_network_bytes_read();
            float netMB = (netBytes >= state.lastNetworkBytes)
                ? ((netBytes - state.lastNetworkBytes) / (1024.0f * 1024.0f))
                : 0.0f;
            state.netMBs = netMB / pollSec;
            state.lastNetworkBytes = netBytes;

            state.videoQueueDepth = get_video_queue_depth();
            state.videoPresentationPending = get_video_presentation_pending();

            if (state.lastNetworkBytes > 0 || get_network_blocks_fetched() > 0) {
                LOGI("net: %.2fMiB/s link=%.2fMiB/s blockFetchMs=%.0f blocksFetched=%llu blocksDiscarded=%llu q=%u",
                    state.netMBs, get_network_last_block_mibs(), get_network_last_block_fetch_ms(),
                    (unsigned long long)get_network_blocks_fetched(),
                    (unsigned long long)get_network_blocks_discarded(),
                    state.videoQueueDepth);
            }

            PollPerformanceMetrics(state); // F3: mesma cadencia de 1Hz dos demais pollers acima

            state.decodedFpsPollAccumMs = 0.0f;
        }

        // Fase 0.4 T5 / G1-G3: checa modo de Foveated Rendering (0=Off, 1=Low, 2=Med, 3=High, 4=Auto)
        state.foveationPollAccumMs += frameMs;
        if (state.foveationPollAccumMs >= AppState::kFoveationPollIntervalMs) {
            state.foveationPollAccumMs = 0.0f;
            const uint32_t fovEnabled = get_foveation_enabled();
            const uint32_t fovMode = get_foveation_mode();
            uint32_t targetLevel = 0;
            float targetOffset = 0.0f;

            if (fovEnabled == 0) {
                targetLevel = 0;
                targetOffset = 0.0f;
            } else if (fovMode == 4) { // Auto: guiado pelo QualityController
                targetLevel = state.activeFoveationLevel;
                targetOffset = state.activeFoveationVerticalOffset;
            } else if (fovMode >= 1 && fovMode <= 3) { // Fixo: Low, Medium, High
                targetLevel = fovMode;
                targetOffset = 0.0f;
            } else { // 0: Off
                targetLevel = 0;
                targetOffset = 0.0f;
            }

            const bool enabledChanged = ((targetLevel != 0) != state.foveationCurrentlyApplied);
            if (enabledChanged ||
                targetLevel != state.foveationCurrentlyAppliedLevel ||
                std::abs(targetOffset - state.foveationCurrentlyAppliedOffset) > 0.1f) {
                ApplyFoveation(state, targetLevel, targetOffset);
            }
        }

        // Fase 0.3 Seção 2: cadencia ~2Hz, sincroniza passthrough com o toggle
        // do usuario (barato quando nao muda: retorna cedo em UpdatePassthrough).
        if (state.supportsPassthrough) {
            state.passthroughPollAccumMs += frameMs;
            if (state.passthroughPollAccumMs >= AppState::kPassthroughPollIntervalMs) {
                state.passthroughPollAccumMs = 0.0f;
                UpdatePassthrough(state);
            }
        }

        // Fase 0.2 T14: mesma cadencia ~1Hz, checa se houve mudanca de status termico
        state.thermalPollAccumMs += frameMs;
        if (state.thermalPollAccumMs >= AppState::kThermalPollIntervalMs) {
            state.thermalPollAccumMs = 0.0f;
            uint32_t currentThermal = get_thermal_level();
            if (currentThermal != state.thermalLevel) {
                state.thermalLevel = currentThermal;
                LOGI("VRPlayerAppVK: Thermal status %u", state.thermalLevel);
                // P-04: nao pede taxa de atualizacao aqui. A regra 1 do QualityController ja
                // mapeia thermal_level>=3 para o nivel Low (target_fps=72), e o bloco de
                // avaliacao de qualidade abaixo e o unico que chama
                // RequestAndConfirmDisplayRefreshRate — dono unico da escrita de
                // state.displayRefreshRate.
            }
        }

        // P-05: registra as 3 threads do pipeline Rust (demux/video/audio) como criticas ao
        // runtime XR — poll simples, mesmo idioma de get_playback_feedback_event/
        // get_video_progress (bridge nao tem callback-pra-Rust). Compara contra o ultimo tid
        // registrado (nao contra "ja registrou alguma vez") porque cada novo video reinicia as
        // 3 threads com tids novos.
        if (state.supportsAndroidThreadSettings && state.pfnSetAndroidApplicationThreadKHR != nullptr) {
            int32_t videoTid = get_video_thread_tid();
            if (videoTid != 0 && videoTid != state.lastRegisteredVideoTid) {
                XrResult r = state.pfnSetAndroidApplicationThreadKHR(
                    state.session, XR_ANDROID_THREAD_TYPE_RENDERER_WORKER_KHR, static_cast<uint32_t>(videoTid));
                state.lastRegisteredVideoTid = videoTid;
                LOGI("VRPlayerAppVK: thread de video (tid=%d) registrada como RENDERER_WORKER (result=%d)", videoTid, r);
            }
            int32_t demuxTid = get_demux_thread_tid();
            if (demuxTid != 0 && demuxTid != state.lastRegisteredDemuxTid) {
                XrResult r = state.pfnSetAndroidApplicationThreadKHR(
                    state.session, XR_ANDROID_THREAD_TYPE_APPLICATION_WORKER_KHR, static_cast<uint32_t>(demuxTid));
                state.lastRegisteredDemuxTid = demuxTid;
                LOGI("VRPlayerAppVK: thread de demux (tid=%d) registrada como APPLICATION_WORKER (result=%d)", demuxTid, r);
            }
            int32_t audioTid = get_audio_thread_tid();
            if (audioTid != 0 && audioTid != state.lastRegisteredAudioTid) {
                XrResult r = state.pfnSetAndroidApplicationThreadKHR(
                    state.session, XR_ANDROID_THREAD_TYPE_APPLICATION_WORKER_KHR, static_cast<uint32_t>(audioTid));
                state.lastRegisteredAudioTid = audioTid;
                LOGI("VRPlayerAppVK: thread de audio (tid=%d) registrada como APPLICATION_WORKER (result=%d)", audioTid, r);
            }
        }
    }
    if (!frameState.shouldRender) {
        state.lastPredictedDisplayTime = frameState.predictedDisplayTime;
    }

    XrFrameBeginInfo beginFrameInfo{XR_TYPE_FRAME_BEGIN_INFO};
    OXR(xrBeginFrame(state.session, &beginFrameInfo));

    std::array<XrCompositionLayerProjectionView, kEyeCount> projectionViews{};
    const bool shouldSubmitLayer = frameState.shouldRender;
    // Underlay order: passthrough (Fase 0.3 Seção 2, quando ativo), direct video layers, projection, then the UI
    // panels, beam and cursor. vrplayer::kFrameLayerCapacity is the worst case of all of them together.
    const XrCompositionLayerBaseHeader* layers[vrplayer::kFrameLayerCapacity]{};
    uint32_t layerCount = 0;
    auto submitLayer = [&](const void* layer) {
        if (layerCount < vrplayer::kFrameLayerCapacity) {
            layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(layer);
        } else {
            LOGE("xrEndFrame: dropping a composition layer, the frame already holds %u", layerCount);
        }
    };
    // Declarada aqui (mesmo escopo de `layers` e `endFrameInfo`) porque
    // xrEndFrame roda FORA do `if (shouldSubmitLayer)` abaixo e le os
    // ponteiros de `layers`.
    XrCompositionLayerPassthroughFB passthroughLayerComp{XR_TYPE_COMPOSITION_LAYER_PASSTHROUGH_FB};

    if (shouldSubmitLayer) {
        std::array<XrView, kEyeCount> views{};
        for (auto& v : views) v.type = XR_TYPE_VIEW;

        XrViewLocateInfo locateInfo{XR_TYPE_VIEW_LOCATE_INFO};
        locateInfo.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        locateInfo.displayTime = frameState.predictedDisplayTime;
        locateInfo.space = state.localSpace;

        XrViewState viewState{XR_TYPE_VIEW_STATE};
        uint32_t viewCountOutput = 0;
        OXR(xrLocateViews(state.session, &locateInfo, &viewState, kEyeCount, &viewCountOutput, views.data()));

        const XrVector3f headCenter = Vec3Scale(
            Vec3Add(views[0].pose.position, views[1].pose.position), 0.5f);

        constexpr XrViewStateFlags kPoseValidFlags =
            XR_VIEW_STATE_POSITION_VALID_BIT | XR_VIEW_STATE_ORIENTATION_VALID_BIT;
        bool poseValidForCalibration = (viewState.viewStateFlags & kPoseValidFlags) == kPoseValidFlags;
        if (poseValidForCalibration && (state.needsOsRecenter || !state.sceneCalibrated)) {
            const auto res = vrplayer::ComputeRecenter(
                state.bedModeEnabled, views[0].pose.orientation, headCenter, 1.5f);
            vrplayer::ApplyRecenter(state, res);
            state.needsOsRecenter = false;
            state.sceneCalibrated = true;
            LOGI("Recenter (OS/calib): bedMode=%d, yaw=%.2f deg, pitch=%.2f deg",
                 (int)state.bedModeEnabled, res.yawOffset * (180.0f / 3.14159265f),
                 res.pitchOffset * (180.0f / 3.14159265f));
        }

        // Processa troca pendente de ambiente virtual 3D com transição suave (Fase 0.5 §3 T3.5 / #53)
        const float kFadeDurationSec = 0.300f; // ~300 ms fade
        auto nowSteady = std::chrono::steady_clock::now();

        const bool introActive = g_introActive.load();
        if (state.introBackdropShown && !introActive &&
            state.envTransitionPhase == EnvironmentTransitionPhase::IDLE) {
            // Reveal the scene behind the intro through the environment fade rather than a hard cut. A transition
            // already in progress is black or fading in on its own.
            state.envTransitionPhase = EnvironmentTransitionPhase::FADING_IN;
            state.envTransitionAlpha = 1.0f;
            state.envTransitionStartTime = nowSteady;
        }
        state.introBackdropShown = introActive;

        if (g_environmentChangeRequested.exchange(false)) {
            std::string targetEnv;
            {
                std::lock_guard<std::mutex> lock(g_environmentMutex);
                targetEnv = g_requestedEnvironmentId;
            }

            if (state.envTransitionPhase == EnvironmentTransitionPhase::IDLE) {
                if (targetEnv != state.currentEnvironmentId) {
                    state.envTransitionTargetId = targetEnv;
                    state.envTransitionPhase = EnvironmentTransitionPhase::FADING_OUT;
                    state.envTransitionStartTime = nowSteady;
                    LOGI("Ambiente: Iniciando transicao fade out para '%s'", targetEnv.c_str());
                }
            } else if (state.envTransitionPhase == EnvironmentTransitionPhase::FADING_OUT) {
                if (targetEnv == state.currentEnvironmentId) {
                    // Reversao imediata do fade-out: ambiente atual ainda esta na GPU
                    state.envTransitionTargetId = targetEnv;
                    state.envTransitionPhase = EnvironmentTransitionPhase::FADING_IN;
                    float elapsedEquivalent = (1.0f - state.envTransitionAlpha) * kFadeDurationSec;
                    state.envTransitionStartTime = nowSteady - std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                        std::chrono::duration<float>(elapsedEquivalent));
                    LOGI("Ambiente: Revertendo fade-out para '%s' (alpha=%.2f)", targetEnv.c_str(), state.envTransitionAlpha);
                } else {
                    state.envTransitionTargetId = targetEnv;
                    LOGI("Ambiente: Alvo de transicao em fade-out atualizado para '%s'", targetEnv.c_str());
                }
            } else if (state.envTransitionPhase == EnvironmentTransitionPhase::FADING_IN) {
                if (targetEnv != state.currentEnvironmentId) {
                    // Reverte o fade-in suavemente de volta para fade-out para o novo alvo
                    state.envTransitionTargetId = targetEnv;
                    state.envTransitionPhase = EnvironmentTransitionPhase::FADING_OUT;
                    float elapsedEquivalent = state.envTransitionAlpha * kFadeDurationSec;
                    state.envTransitionStartTime = nowSteady - std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                        std::chrono::duration<float>(elapsedEquivalent));
                    LOGI("Ambiente: Interrompendo fade-in para novo alvo '%s' (alpha=%.2f)", targetEnv.c_str(), state.envTransitionAlpha);
                }
            } else {
                // LOADING_WORKER ou GPU_SWAP: registra novo alvo
                state.envTransitionTargetId = targetEnv;
                LOGI("Ambiente: Transicao em andamento, proximo alvo pendente '%s'", targetEnv.c_str());
            }
        }

        // Atualização da máquina de estados de transição de ambiente
        if (state.envTransitionPhase == EnvironmentTransitionPhase::FADING_OUT) {
            float elapsed = std::chrono::duration<float>(nowSteady - state.envTransitionStartTime).count();
            state.envTransitionAlpha = std::min(1.0f, elapsed / kFadeDurationSec);
            if (state.envTransitionAlpha >= 1.0f) {
                state.envTransitionAlpha = 1.0f;

                if (state.envTransitionTargetId == state.currentEnvironmentId) {
                    state.envTransitionPhase = EnvironmentTransitionPhase::FADING_IN;
                    state.envTransitionStartTime = nowSteady;
                    LOGI("Ambiente: Alvo coincide com ambiente atual, iniciando fade in direto");
                } else {
                    state.envTransitionPhase = EnvironmentTransitionPhase::LOADING_WORKER;
                    state.envWorkerFinished = false;

                    if (state.envWorkerThread.joinable()) {
                        state.envWorkerThread.join();
                    }

                    std::string targetEnv = state.envTransitionTargetId;
                    AAssetManager* assetMgr = (state.app && state.app->activity) ? state.app->activity->assetManager : nullptr;

                    state.envWorkerThread = std::thread([&state, assetMgr, targetEnv]() {
                        state.envLoadedData = LoadEnvironmentCpuData(assetMgr, targetEnv, state.supportsAstc);
                        state.envWorkerFinished = true;
                    });
                }
            }
        } else if (state.envTransitionPhase == EnvironmentTransitionPhase::LOADING_WORKER) {
            state.envTransitionAlpha = 1.0f;
            if (state.envWorkerFinished.load()) {
                if (state.envWorkerThread.joinable()) {
                    state.envWorkerThread.join();
                }
                state.envTransitionPhase = EnvironmentTransitionPhase::GPU_SWAP;
            }
        }

        if (state.envTransitionPhase == EnvironmentTransitionPhase::GPU_SWAP) {
            state.envTransitionAlpha = 1.0f;
            // Synchronize with in-flight frame fences (< 1ms) without calling vkDeviceWaitIdle
            WaitForAllFences(state);

            ApplyLoadedEnvironment(state, state.envLoadedData);
            state.envLoadedData = CpuEnvironmentData{};
            // The main screen moved to the new room's defaults; a saved second-screen transform, if Kotlin sends one,
            // is applied once the environment settles and overrides this.
            if (state.second.screen.IsOpen()) {
                PlaceSecondScreenBesideMain(state);
            }

            state.envTransitionPhase = EnvironmentTransitionPhase::FADING_IN;
            state.envTransitionStartTime = std::chrono::steady_clock::now();
            LOGI("Ambiente: GPU swap concluido para '%s', iniciando fade in", state.currentEnvironmentId.c_str());
        } else if (state.envTransitionPhase == EnvironmentTransitionPhase::FADING_IN) {
            float elapsed = std::chrono::duration<float>(nowSteady - state.envTransitionStartTime).count();
            state.envTransitionAlpha = std::max(0.0f, 1.0f - (elapsed / kFadeDurationSec));
            if (state.envTransitionAlpha <= 0.0f) {
                state.envTransitionAlpha = 0.0f;
                state.envTransitionPhase = EnvironmentTransitionPhase::IDLE;
                LOGI("Ambiente: Transicao para '%s' concluida com sucesso", state.currentEnvironmentId.c_str());
                if (!state.envTransitionTargetId.empty() && state.envTransitionTargetId != state.currentEnvironmentId) {
                    state.envTransitionPhase = EnvironmentTransitionPhase::FADING_OUT;
                    state.envTransitionStartTime = std::chrono::steady_clock::now();
                    LOGI("Ambiente: Iniciando transicao pendente fade out para '%s'", state.envTransitionTargetId.c_str());
                }
            }
        }

        // Estagio 4/5: Processar interacoes apos obtermos a posicao da cabeca
        UpdateBrowserPose(state);
        UpdateInteraction(state, frameState.predictedDisplayTime, headCenter, views[0].pose.orientation);
        if (g_logHeadPose.load(std::memory_order_relaxed)) {
            LogHeadPose(state, frameState.predictedDisplayTime, viewState.viewStateFlags, headCenter,
                        views[0].pose.orientation);
        }

        // Head orientation for the spatial audio pipeline (Rust)
        {
            // The adb camera offset (debug builds only) turns the listener with the view, so
            // Ambisonics head tracking can be checked from a recording without a wearer.
            XrQuaternionf listener = views[0].pose.orientation;
            const float dbgYaw = g_debugCameraYaw.load();
            const float dbgPitch = g_debugCameraPitch.load();
            const float dbgRoll = g_debugCameraRoll.load();
            if (dbgYaw != 0.0f || dbgPitch != 0.0f || dbgRoll != 0.0f) {
                XrPosef headRotation{views[0].pose.orientation, {0.0f, 0.0f, 0.0f}};
                listener = QuatFromMat4(Mat4Multiply(
                    Mat4FromXrPose(headRotation), Mat4FromYawPitchRoll(dbgYaw, dbgPitch, dbgRoll)));
            }
            set_head_pose_orientation(listener.x, listener.y, listener.z, listener.w);
        }

        // Estagio 5: leitura do ScreenMode a cada frame (mesmo que o GLES:
        // vr_player_app.cpp:993 "m_screenMode = static_cast<ScreenMode>(get_3d_mode())")
        {
            ScreenMode newMode = static_cast<ScreenMode>(get_3d_mode());
            if (newMode != state.screenMode) {
                StereoParams spLog = GetStereoParams(newMode, 0);
                LOGI("Video: ScreenMode -> %s (stereoLayout=%d, polar180=%d, swapEyes=%d, cubemapLayout=%d, projectionType=%d)",
                    ScreenModeName(newMode), spLog.stereoLayout, spLog.polar180 & 0xFF, spLog.swapEyes, spLog.cubemapLayout, spLog.projectionType);
                state.screenMode = newMode;
                ApplyDynamicAspectRatio(state);
            }
        }
        // T-HDR: mesma cadencia de leitura por frame que screenMode acima.
        state.isHdr = static_cast<int>(get_video_is_hdr());

        // Screen curvature synchronization requested via JNI
        if (::g_screenCurvatureDirty.exchange(false)) {
            state.screenCurvature = ::g_screenCurvature.load();
            LOGI("Screen: Curvature updated via JNI -> %.2f", state.screenCurvature);
        }
        if (::g_screenAspectDirty.exchange(false)) {
            const uint64_t packed = ::g_screenAspect.load();
            state.screenAspect = {static_cast<uint32_t>(packed >> 32), static_cast<uint32_t>(packed & 0xFFFFFFFFu)};
            LOGI("Screen: aspect updated via JNI -> %u:%u", state.screenAspect.width, state.screenAspect.height);
            // A photo keeps its own aspect; the video screen takes the new shape when the photo closes.
            if (!state.photoActive) {
                state.lastAspectVideoWidth = 0;
                ApplyDynamicAspectRatio(state);
            }
        }
        UpdateCurvedScreenVertexBuffer(state);

        // Virtual screen position/scale — same baseline as GLES path
        // (vr_player_app.cpp: m_screenPosition = {0, 1.5, -2},
        //  m_screenScale = {1.6, 0.9}), adjustable via thumbstick (Stage 6)
        // and offset by scene/recenter above.
        SceneTransforms sceneForScreen = ComputeSceneTransforms(state, headCenter);
        const Mat4 screenModel = Mat4Multiply(
            sceneForScreen.screenModelNoScale,
            Mat4Scale(state.screenScaleX, state.screenScaleY, 1.0f));
        const bool isCurved = (state.screenCurvature > 1e-4f);
        const Mat4 effectiveVideoModel = isCurved ? sceneForScreen.screenModelNoScale : screenModel;
        const Mat4 secondScreenModel =
            Mat4Multiply(sceneForScreen.secondScreenModelNoScale,
                         Mat4Scale(state.second.screen.scale.x, state.second.screen.scale.y, 1.0f));

        // Orientação inicial vinda dos metadados do container (MP4 prhd / AVSphericalMapping)
        {
            float initYaw = 0.0f;
            float initPitch = 0.0f;
            float initRoll = 0.0f;
            if (consume_initial_orientation(&initYaw, &initPitch, &initRoll) != 0) {
                // Aplica rotação de yaw apenas à esfera de vídeo, preservando a calibração de cabeça
                // do usuário em sceneYawOffset. Pitch e roll são deliberadamente ignorados para manter
                // o horizonte nivelado e prevenir enjoo de movimento (simulator sickness) em VR.
                state.videoSphereYawOffset = -initYaw;
                LOGI("Video: Applied initial sphere orientation from metadata (yaw=%.2f rad / %.1f deg)",
                     initYaw, initYaw * 180.0f / 3.14159265f);
            }
        }
        const bool sphereMode = IsSphereMode(state.screenMode);
        const bool stereoFlat = IsFlatStereoMode(state.screenMode);

        if (g_scrubOverlayVisible.load()) {
            static int scrubDebugFrameCount = 0;
            if ((scrubDebugFrameCount++ % 30) == 0) {
                LOGI("scrub overlay debug: mode=%d sphereMode=%d ready=%d hasVideoFrame=%d",
                     (int)state.screenMode, (int)sphereMode, (int)state.scrubOverlayReady,
                     (int)(state.activeVideoFrame != nullptr));
            }
        }

        // Process static photo upload or cleanup (Phase 0.3 Section 8)
        if (g_photoDirty.exchange(false)) {
            // The other frame in flight may still sample photoImage through photoDescriptorSet: the
            // re-upload, the destroy, and the descriptor rewrite below must wait for it to finish.
            WaitForAllFences(state);
            bool active = g_photoActive.load();
            if (active) {
                std::vector<uint8_t> rgba;
                uint32_t w = 0, h = 0, sm = 0;
                {
                    std::lock_guard<std::mutex> lock(g_photoMutex);
                    rgba = std::move(g_photoRgba);
                    w = g_photoWidth;
                    h = g_photoHeight;
                    sm = g_photoScreenMode;
                }
                if (!rgba.empty() && w > 0 && h > 0 && rgba.size() >= (size_t)w * h * 4 &&
                    EnsurePhotoTexture(state, w, h)) {
                    UpdateUiImageFromBytes(state, rgba.data(), w, h, state.photoImage, 0, state.photoMipLevels);
                    state.photoGeneration++;
                    state.photoActive = true;
                    state.photoScreenMode = static_cast<ScreenMode>(sm);
                    state.photoWidth = w;
                    state.photoHeight = h;
                    state.lastAspectVideoWidth = 0;
                    state.lastAspectVideoHeight = 0;
                    const float photoAspect = vrplayer::CalculateContentAspectRatio(w, h, state.photoScreenMode);
                    const auto fit = vrplayer::ComputeFitBounds(photoAspect, state.baseScaleX, state.baseScaleY);
                    const auto shown = ComputeScreenFit(state, photoAspect);
                    state.screenScaleX = shown.x;
                    state.screenScaleY = shown.y;
                    state.defaultScreenScaleX = fit.x;
                    state.defaultScreenScaleY = fit.y;
                    LOGI("Photo: texture loaded %ux%u in mode %s (scale=%.2fx%.2f)",
                         w, h, ScreenModeName(state.photoScreenMode), shown.x, shown.y);
                }
            } else {
                state.photoActive = false;
                state.photoWidth = 0;
                state.photoHeight = 0;
                DestroyPhotoTexture(state);
                state.lastAspectVideoWidth = 0;
                state.lastAspectVideoHeight = 0;
                if (state.videoWidth > 0 && state.videoHeight > 0) {
                    ApplyDynamicAspectRatio(state);
                } else {
                    const auto fit = vrplayer::ComputeFitBounds(
                        vrplayer::kDefaultAspectRatio, state.baseScaleX, state.baseScaleY);
                    const auto shown = ComputeScreenFit(state, vrplayer::kDefaultAspectRatio);
                    state.screenScaleX = shown.x;
                    state.screenScaleY = shown.y;
                    state.defaultScreenScaleX = fit.x;
                    state.defaultScreenScaleY = fit.y;
                }
                LOGI("Photo: texture unloaded (scale restored=%.2fx%.2f)", state.screenScaleX, state.screenScaleY);
            }
        }

        // Preview de arrasto (T-seek-ff): processa upload pendente uma vez
        // por frame (nao por olho) — ver g_scrubOverlay* acima.
        if (g_scrubOverlayDirty.exchange(false)) {
            std::vector<uint8_t> rgba;
            uint32_t w = 0, h = 0;
            {
                std::lock_guard<std::mutex> lock(g_scrubOverlayMutex);
                rgba = g_scrubOverlayRgba;
                w = g_scrubOverlayWidth;
                h = g_scrubOverlayHeight;
            }
            if (!rgba.empty() && w > 0 && h > 0 && rgba.size() >= (size_t)w * h * 4) {
                EnsureScrubOverlayTexture(state, w, h);
                UpdateUiImageFromBytes(state, rgba.data(), w, h, state.scrubOverlayImage);
                static bool loggedUpload = false;
                if (!loggedUpload) {
                    loggedUpload = true;
                    LOGI("scrub overlay: textura criada/atualizada %ux%u, ready=%d", w, h, (int)state.scrubOverlayReady);
                }
            } else {
                static bool loggedRejected = false;
                if (!loggedRejected) {
                    loggedRejected = true;
                    LOGI("scrub overlay: upload rejeitado, w=%u h=%u rgba.size=%zu", w, h, rgba.size());
                }
            }
        }

        // Subtitles (PGS + Canvas-rasterized text/ASS): update once per frame before the eye render pass.
        UpdateSubtitlesForFrame(state);

        // Avaliacao de Qualidade Adaptativa & Escala de Resolucao unificada via Rust media-logic (F1/F2)
        //
        // P-02: QualitySample foi
        // desenhado para amostragem ~1Hz (ver doc do struct em
        // rust/media-logic/src/quality.rs) mas era avaliado a cada frame renderizado
        // (~90Hz) — a historese das regras vira uma cascata de dezenas de ms em vez de
        // segundos. state.renderResolutionScale/qualityLevel/etc. sao campos de AppState
        // que persistem entre frames, entao so o CALL precisa ser throttled — o valor
        // resolvido continua sendo aplicado todo frame a partir do cache implicito nesses
        // campos.
        // state.lastFrameMs (nao a local frameMs, fora de escopo aqui) — ver linha ~5020,
        // onde e escrita a partir do mesmo delta de pacing do compositor.
        state.qualityPollAccumMs += state.lastFrameMs;
        if (state.qualityPollAccumMs >= AppState::kQualityPollIntervalMs) {
            state.qualityPollAccumMs = 0.0f;

            state.upscalingMode = get_upscaling_mode();
            float renderScale = 1.0f;
            float sharpness = 0.0f;
            uint32_t enableMqsr = 0;
            uint32_t enableSgsr = 0;
            uint32_t foveationLevel = 0;
            float foveationVerticalOffset = 0.0f;
            float targetFps = 90.0f;
            uint32_t qualityLevel = 1;
            uint32_t transitionReason = 0;

            quality_controller_evaluate_and_resolve(
                state.thermalLevel,
                state.smoothedGpuTimeMs,
                state.lastFrameMs,
                state.droppedFps,
                state.displayRefreshRate,
                state.upscalingMode,
                static_cast<uint32_t>(state.screenMode),
                state.videoWidth,
                state.videoHeight,
                &renderScale,
                &sharpness,
                &enableMqsr,
                &enableSgsr,
                &foveationLevel,
                &foveationVerticalOffset,
                &targetFps,
                &qualityLevel,
                &transitionReason
            );

            state.renderResolutionScale = renderScale;
            state.upscalingSharpness = (enableSgsr != 0) ? sharpness : 0.0f;
            state.upscalingEnabled = (state.upscalingMode != 0);
            state.qualityLevel = qualityLevel;
            state.qualityReason = transitionReason;
            state.activeFoveationLevel = foveationLevel;
            state.activeFoveationVerticalOffset = foveationVerticalOffset;

            // Se targetFps mudou e difere do displayRefreshRate atual, requisita ajuste ao
            // compositor OpenXR. P-01/P-04: unico caminho que escreve state.displayRefreshRate
            // a partir de uma requisicao — e RequestAndConfirmDisplayRefreshRate so atualiza o
            // campo a partir da leitura confirmada via xrGetDisplayRefreshRateFB, nunca do
            // valor pedido.
            if (state.pfnRequestDisplayRefreshRateFB != nullptr && std::abs(targetFps - state.displayRefreshRate) > 1.0f) {
                LOGI("VRPlayerAppVK: QualityController ajustando refresh rate para %.0fHz (motivo: %u)",
                    targetFps, transitionReason);
                RequestAndConfirmDisplayRefreshRate(state, targetFps);
            }
        }

        // Direct video layer: the video, or the photo shown in its place, is converted into its own swapchains and
        // shown as quad/cylinder/equirect layers; the eye buffer then only carries a hole where the screen is. Anything
        // the predicate rejects keeps the eye buffer.
        DestroyExpiredVideoLayerChains(state);
        const bool photoShown = state.photoActive && state.photoTextureReady;
        const vrplayer::PhotoPlacement photoPlacement = vrplayer::ComputePhotoPlacement(
            state.screenScaleX, state.screenScaleY, g_photoZoom.load(), g_photoPanX.load(), g_photoPanY.load());
        VideoLayerSource layerSource;
        if (photoShown) {
            layerSource = VideoLayerSourceForPhoto(state, photoPlacement);
        } else if (state.activeVideoFrame != nullptr) {
            layerSource = VideoLayerSourceForFrame(state, *state.activeVideoFrame);
        }
        const vrplayer::VideoLayerLayout videoLayerLayout = vrplayer::VideoLayerLayoutForMode(layerSource.mode);
        // RecordPhotoFrame draws a flat photo on the flat quad even when the video screen is curved.
        const bool curvedLayer = isCurved && !photoShown;
        vrplayer::DirectVideoLayerInputs directInputs;
        directInputs.featureEnabled = g_directVideoLayerEnabled.load() && !g_captureRequested.load();
        directInputs.screenMode = layerSource.mode;
        directInputs.hasVideoFrame = state.activeVideoFrame != nullptr;
        directInputs.photoActive = photoShown;
        // Chroma key and packed alpha only take effect while passthrough is active (see RecordVideoFlat/RecordStereoFrame).
        const uint32_t effectiveChromaMode = state.passthroughActive ? get_chroma_key_enabled() : 0;
        directInputs.chromaKeyActive = effectiveChromaMode == 1;
        directInputs.packedAlphaActive = effectiveChromaMode >= 2;
        directInputs.curvedScreen = curvedLayer;
        directInputs.cylinderSupported = state.supportsCylinder;
        directInputs.equirectSupported = state.supportsEquirect2;
        directInputs.contentFitsLayer =
            vrplayer::FitsVideoLayerWithoutDownscale(layerSource.visibleWidth, layerSource.visibleHeight,
                                                     videoLayerLayout, state.videoLayer.maxWidth, state.videoLayer.maxHeight);
        directInputs.swapchainsReady =
            vrplayer::IsVideoLayerCandidate(directInputs) &&
            PrepareVideoLayerChains(state, layerSource, videoLayerLayout,
                                    vrplayer::UsesPerEyeVideoLayers(videoLayerLayout, get_mono_view() != 0));
        bool useDirectVideo = vrplayer::ShouldUseDirectVideoLayer(directInputs);
        if (useDirectVideo) {
            useDirectVideo = UpdateVideoLayerImages(state, layerSource, videoLayerLayout);
        }

        // R-07: reseta os contadores de draw call/triangulo uma vez por frame (nao por olho) —
        // agregados em AppState.lastFrameDrawCallCount/lastFrameTriangleCount ao final do loop.
        g_frameDrawCallCount = 0;
        g_frameTriangleCount = 0;

        const ScreenMode effectiveRenderMode =
            (state.photoActive && state.photoTextureReady) ? state.photoScreenMode : state.screenMode;
        if (IsFisheyeMode(effectiveRenderMode)) {
            EnsureFisheyeGeometry(state, get_fisheye_fov());
        }

        for (int eye = 0; eye < kEyeCount; eye++) {
            EyeSwapchain& eyeChain = state.eyes[eye];

            XrSwapchainImageAcquireInfo acquireInfo{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
            uint32_t imageIndex = 0;
            OXR(xrAcquireSwapchainImage(eyeChain.handle, &acquireInfo, &imageIndex));

            XrSwapchainImageWaitInfo waitInfo{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
            waitInfo.timeout = XR_INFINITE_DURATION;
            OXR(xrWaitSwapchainImage(eyeChain.handle, &waitInfo));

            const Mat4 viewBase = Mat4RigidInverse(Mat4FromXrPose(views[eye].pose));
            Mat4 view = viewBase;
            const float dbgYaw = g_debugCameraYaw.load();
            const float dbgPitch = g_debugCameraPitch.load();
            const float dbgRoll = g_debugCameraRoll.load();
            const float dbgX = g_debugCameraX.load();
            const float dbgY = g_debugCameraY.load();
            const float dbgZ = g_debugCameraZ.load();
            if (dbgYaw != 0.0f || dbgPitch != 0.0f || dbgRoll != 0.0f || dbgX != 0.0f || dbgY != 0.0f || dbgZ != 0.0f) {
                Mat4 rot = Mat4RigidInverse(Mat4FromYawPitchRoll(dbgYaw, dbgPitch, dbgRoll));
                Mat4 trans = Mat4Translation(-dbgX, -dbgY, -dbgZ);
                view = Mat4Multiply(Mat4Multiply(rot, trans), viewBase);
            }
            const Mat4 proj = Mat4ProjectionFromFov(views[eye].fov, 0.05f, 100.0f);
            const Mat4 mvp  = Mat4Multiply(Mat4Multiply(proj, view), effectiveVideoModel);
            const Mat4 fallbackMvp = Mat4Multiply(Mat4Multiply(proj, view), screenModel);
            state.second.mvp = Mat4Multiply(Mat4Multiply(proj, view), secondScreenModel);

            const int32_t renderW = static_cast<int32_t>(eyeChain.width * state.renderResolutionScale);
            const int32_t renderH = static_cast<int32_t>(eyeChain.height * state.renderResolutionScale);
            const VkExtent2D extent{static_cast<uint32_t>(renderW), static_cast<uint32_t>(renderH)};
            VkFramebuffer fb = eyeChain.framebuffers[imageIndex];

            VkCommandBuffer cmd = state.commandBuffers[state.currentFrameIndex][eye];
            VKR(vkResetCommandBuffer(cmd, 0));
            VkCommandBufferBeginInfo beginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            VKR(vkBeginCommandBuffer(cmd, &beginInfo));

            // Modo Ambiente: passe de reducao do halo, 1x
            // por frame (nao por olho), gravado
            // no comeco do command buffer do 1o olho, antes do render pass
            // principal desse olho comecar.
            if (eye == 0) {
                RecordAmbientDownsample(state, cmd);
            }

            const uint32_t queryStart = state.currentFrameIndex * 4 + eye * 2;
            const uint32_t queryEnd = queryStart + 1;
            if (state.queryPool != VK_NULL_HANDLE) {
                vkCmdResetQueryPool(cmd, state.queryPool, queryStart, 2);
                vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, state.queryPool, queryStart);
            }

            if (introActive) {
                RecordIntroBackdrop(state, cmd, fb, extent);
            } else if (state.photoActive && state.photoTextureReady) {
                const ScreenMode pMode = state.photoScreenMode;
                const bool pSphere = IsSphereMode(pMode);
                const StereoParams sp = GetStereoParams(pMode, eye);

                Mat4 pScreenModel;
                if (pSphere) {
                    Mat4 baseSphereModel = Mat4Multiply(
                        Mat4Translation(headCenter.x, headCenter.y, headCenter.z),
                        state.sceneOrientationMatrix);
                    pScreenModel = IsFisheyeMode(pMode)
                        ? Mat4Multiply(baseSphereModel, Mat4Scale(kSphereRadius, kSphereRadius, kSphereRadius))
                        : baseSphereModel;
                } else {
                    pScreenModel = Mat4Multiply(
                        sceneForScreen.screenModelNoScale,
                        Mat4Multiply(
                            Mat4Translation(photoPlacement.offsetX, photoPlacement.offsetY, 0.0f),
                            Mat4Scale(photoPlacement.width, photoPlacement.height, 1.0f)
                        )
                    );
                }
                const Mat4 photoMvp = Mat4Multiply(Mat4Multiply(proj, view), pScreenModel);
                if (useDirectVideo) {
                    RecordVideoHole(state, cmd, fb, extent, photoMvp, proj, view, headCenter, views[eye].pose.position, eye, pSphere, true);
                } else {
                    RecordPhotoFrame(state, cmd, fb, extent, photoMvp, proj, view, headCenter, views[eye].pose.position, pSphere, eye, sp);
                }
            } else if (state.activeVideoFrame != nullptr) {
                if (useDirectVideo) {
                    RecordVideoHole(state, cmd, fb, extent, mvp, proj, view, headCenter, views[eye].pose.position, eye, sphereMode, false);
                } else if (sphereMode || stereoFlat) {
                    const Mat4 sphereRot = state.bedModeEnabled ?
                        Mat4Multiply(state.sceneOrientationMatrix, Mat4RotationY(sphereMode ? state.videoSphereYawOffset : 0.0f)) :
                        Mat4RotationY(state.sceneYawOffset + (sphereMode ? state.videoSphereYawOffset : 0.0f));
                    const Mat4 sphereModel = Mat4Multiply(
                        Mat4Translation(headCenter.x, headCenter.y, headCenter.z),
                        sphereRot);
                    const Mat4 effectiveSphereModel = IsFisheyeMode(state.screenMode)
                        ? Mat4Multiply(sphereModel, Mat4Scale(kSphereRadius, kSphereRadius, kSphereRadius))
                        : sphereModel;
                    const Mat4 sphereMvp = Mat4Multiply(Mat4Multiply(proj, view), effectiveSphereModel);
                    StereoParams sp = GetStereoParams(state.screenMode, eye);
                    RecordStereoFrame(state, cmd, fb, extent, mvp, proj, view, headCenter, views[eye].pose.position, sphereMode, sphereMvp, eye, sp);
                } else {
                    RecordVideoFlat(state, cmd, fb, extent, mvp, proj, view, headCenter, views[eye].pose.position, eye, state.activeVideoFrame);
                }
            } else {
                RecordFallbackQuad(state, cmd, fb, extent, fallbackMvp, proj, view, headCenter, views[eye].pose.position, eye);
            }

            if (state.queryPool != VK_NULL_HANDLE) {
                vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, state.queryPool, queryEnd);
            }

            VKR(vkEndCommandBuffer(cmd));

            VkSubmitInfo submitInfo{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            submitInfo.commandBufferCount = 1;
            submitInfo.pCommandBuffers = &cmd;
            VkFence submitFence = VK_NULL_HANDLE;
            if (eye == kEyeCount - 1) {
                VKR(vkResetFences(state.vkDevice, 1, &state.inFlightFences[state.currentFrameIndex]));
                submitFence = state.inFlightFences[state.currentFrameIndex];
            }
            VKR(vkQueueSubmit(state.vkQueue, 1, &submitInfo, submitFence));
            // The read covers both eyes' queries, and each eye resets only its own.
            if (eye == kEyeCount - 1) {
                state.timestampsPending[state.currentFrameIndex] = state.queryPool != VK_NULL_HANDLE;
            }

            if (g_captureRequested.load()) {
                CaptureFramePpm(state, eyeChain.images[imageIndex].image,
                                static_cast<uint32_t>(renderW), static_cast<uint32_t>(renderH), eye);
            }

            XrSwapchainImageReleaseInfo releaseInfo{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            OXR(xrReleaseSwapchainImage(eyeChain.handle, &releaseInfo));

            projectionViews[eye].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
            projectionViews[eye].pose = views[eye].pose;
            projectionViews[eye].fov  = views[eye].fov;
            projectionViews[eye].subImage.swapchain = eyeChain.handle;
            projectionViews[eye].subImage.imageRect.offset = {0, 0};
            projectionViews[eye].subImage.imageRect.extent = {renderW, renderH};
        }

        // R-07: publica os contadores do frame completo (os dois olhos) para o HUD/CSV de debug.
        state.lastFrameDrawCallCount = g_frameDrawCallCount;
        state.lastFrameTriangleCount = g_frameTriangleCount;

        XrCompositionLayerProjection projectionLayer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        projectionLayer.space     = state.localSpace;
        projectionLayer.viewCount = kEyeCount;
        projectionLayer.views     = projectionViews.data();

        // F2: Meta Quest Super Resolution (XR_FB_composition_layer_settings)
        XrCompositionLayerSettingsFB mqsrSettings{XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB};
        mqsrSettings.layerFlags =
            vrplayer::ResolveProjectionLayerSettingsFlags(state.supportsMqsr, state.upscalingEnabled);
        if (mqsrSettings.layerFlags != 0) {
            projectionLayer.next = &mqsrSettings;
        } else {
            projectionLayer.next = nullptr;
        }

        // Fase 0.3 Seção 2: com passthrough ativo o projection layer precisa
        // compor com o alpha do swapchain (senao o compositor ignora o alpha
        // e o passthrough fica totalmente coberto pelo retangulo do eye buffer).
        // O clear dos Record* passa a usar alpha 0 (ver PassthroughEnvAlpha),
        // entao tudo que nao for desenhado (fundo ao redor do video 2D) revela
        // o mundo real; o quad/esfera de video seguem opacos (alpha 1).
        // The direct video layers need the same blend: the screen hole is alpha 0 and the video layer behind it shows
        // through. Outside the hole the clear alpha stays 1 without passthrough (PassthroughEnvAlpha), so the
        // surroundings remain opaque.
        if (state.passthroughActive || useDirectVideo) {
            projectionLayer.layerFlags |= XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        }

        // R-01: Submeter painéis 2D (UI, Controles, Modal) e o Cursor como XrCompositionLayerQuad
        // para amostragem direta pelo hardware compositor da Meta (máxima nitidez de texto).
        SceneTransforms scene = ComputeSceneTransforms(state, headCenter);

        // Painel 1: Home (UI / File Browser)
        XrCompositionLayerCylinderKHR uiCylinder{XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR};
        uiCylinder.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        uiCylinder.space = state.localSpace;
        uiCylinder.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        uiCylinder.subImage.swapchain = state.uiPanelSwapchain.handle;
        uiCylinder.subImage.imageRect.offset = {0, 0};
        uiCylinder.subImage.imageRect.extent = {static_cast<int32_t>(kUiTexWidth), static_cast<int32_t>(kUiTexHeight)};
        if (state.bedModeEnabled) {
            uiCylinder.pose.position = Vec3Add(scene.uiCenter, vrplayer::Mat4TransformVector(scene.uiModelNoScale, {0.0f, 0.0f, state.uiCylinderRadius}));
            uiCylinder.pose.orientation = scene.uiOrientation;
        } else {
            XrVector3f toHead = Vec3Sub(headCenter, scene.uiCenter);
            toHead.y = 0.0f;
            float toHeadLen = sqrtf(toHead.x * toHead.x + toHead.z * toHead.z);
            float uiYaw = (toHeadLen > 1e-4f) ? atan2f(toHead.x / toHeadLen, toHead.z / toHeadLen) : state.sceneYawOffset;
            uiCylinder.pose.position = Vec3Add(scene.uiCenter, Vec3RotateY({0.0f, 0.0f, state.uiCylinderRadius}, uiYaw));
            uiCylinder.pose.orientation = QuatFromYaw(uiYaw);
        }
        uiCylinder.radius = state.uiCylinderRadius;
        uiCylinder.centralAngle = state.uiCylinderCentralAngle;
        uiCylinder.aspectRatio = static_cast<float>(kUiTexWidth) / static_cast<float>(kUiTexHeight);

        // Painel 2: Controls
        XrCompositionLayerCylinderKHR controlsCylinder{XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR};
        controlsCylinder.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        controlsCylinder.space = state.localSpace;
        controlsCylinder.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        controlsCylinder.subImage.swapchain = state.controlsPanelSwapchain.handle;
        controlsCylinder.subImage.imageRect.offset = {0, 0};
        controlsCylinder.subImage.imageRect.extent = {static_cast<int32_t>(kControlsTexWidth), static_cast<int32_t>(kControlsTexHeight)};
        controlsCylinder.pose.position = vrplayer::ComputeControlsCylinderCenter3DoF(scene.controlsCenter, scene.controlsModelNoScale, kControlsCylinderRadius);
        controlsCylinder.pose.orientation = scene.controlsOrientation;
        controlsCylinder.radius = kControlsCylinderRadius;
        controlsCylinder.centralAngle = kControlsCylinderCentralAngle;
        controlsCylinder.aspectRatio = static_cast<float>(kControlsTexWidth) / static_cast<float>(kControlsTexHeight);

        // Painel 3: Modal frontal (3o Quad flutuante)
        XrCompositionLayerQuad modalQuad{XR_TYPE_COMPOSITION_LAYER_QUAD};
        modalQuad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        modalQuad.space = state.localSpace;
        modalQuad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        modalQuad.subImage.swapchain = state.modalPanelSwapchain.handle;
        modalQuad.subImage.imageRect.offset = {0, 0};
        modalQuad.subImage.imageRect.extent = {static_cast<int32_t>(kModalTexWidth), static_cast<int32_t>(kModalTexHeight)};
        modalQuad.pose.position = scene.modalCenter;
        modalQuad.pose.orientation = scene.modalOrientation;
        modalQuad.size = {kModalPanelScaleX, kModalPanelScaleY};

        // Browser panel: quad and cylinder
        XrCompositionLayerQuad browserQuad{XR_TYPE_COMPOSITION_LAYER_QUAD};
        browserQuad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        browserQuad.space = state.localSpace;
        browserQuad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        browserQuad.subImage.swapchain = state.browserPanelSwapchain.handle;
        browserQuad.subImage.imageRect.offset = {0, 0};
        browserQuad.subImage.imageRect.extent = {static_cast<int32_t>(kBrowserTexWidth), static_cast<int32_t>(kBrowserTexHeight)};
        browserQuad.pose.position = scene.browserCenter;
        browserQuad.pose.orientation = scene.browserOrientation;
        browserQuad.size = {state.browserScaleX, state.browserScaleY};

        float browserScaleFactor = state.browserScaleX / kBrowserPanelScaleX;
        float cylinderRadius = kBrowserCylinderRadius * browserScaleFactor;
        XrCompositionLayerCylinderKHR browserCylinder{XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR};
        browserCylinder.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        browserCylinder.space = state.localSpace;
        browserCylinder.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        browserCylinder.subImage.swapchain = state.browserPanelSwapchain.handle;
        browserCylinder.subImage.imageRect.offset = {0, 0};
        browserCylinder.subImage.imageRect.extent = {static_cast<int32_t>(kBrowserTexWidth), static_cast<int32_t>(kBrowserTexHeight)};
        if (state.bedModeEnabled) {
            browserCylinder.pose.position = Vec3Add(scene.browserCenter, vrplayer::Mat4TransformVector(scene.browserModelNoScale, {0.0f, 0.0f, cylinderRadius}));
            browserCylinder.pose.orientation = scene.browserOrientation;
        } else {
            browserCylinder.pose.position = Vec3Add(scene.browserCenter, Vec3RotateY({0.0f, 0.0f, cylinderRadius}, scene.browserYaw));
            browserCylinder.pose.orientation = QuatFromYaw(scene.browserYaw);
        }
        browserCylinder.radius = cylinderRadius;
        browserCylinder.centralAngle = kBrowserCylinderCentralAngle;
        browserCylinder.aspectRatio = (float)kBrowserTexWidth / (float)kBrowserTexHeight;

        // Retículo do Laser no topo de todos os painéis
        // Raio Laser (Beam) como XrCompositionLayerQuad submetido após os painéis e antes do retículo do cursor (R-01)
        XrCompositionLayerQuad beamQuad{XR_TYPE_COMPOSITION_LAYER_QUAD};
        bool beamActive = false;
        if (state.beamVisible && state.hasRay) {
            const float beamLength = state.isScreenGrabbed ? state.grabDistance : state.lastHitDist;
            XrVector3f p0 = state.lastRayOrigin;
            XrVector3f p1 = state.cursorDotVisible ? state.cursorDotPos : XrVector3f{
                p0.x + state.lastRayDir.x * beamLength,
                p0.y + state.lastRayDir.y * beamLength,
                p0.z + state.lastRayDir.z * beamLength
            };

            XrVector3f delta = { p1.x - p0.x, p1.y - p0.y, p1.z - p0.z };
            float len = sqrtf(delta.x * delta.x + delta.y * delta.y + delta.z * delta.z);
            if (len > 0.05f) {
                XrVector3f dir = { delta.x / len, delta.y / len, delta.z / len };
                XrVector3f mid = { (p0.x + p1.x) * 0.5f, (p0.y + p1.y) * 0.5f, (p0.z + p1.z) * 0.5f };

                // Vetor do ponto médio até a cabeça do observador
                XrVector3f toHead = { headCenter.x - mid.x, headCenter.y - mid.y, headCenter.z - mid.z };
                float thLen = sqrtf(toHead.x * toHead.x + toHead.y * toHead.y + toHead.z * toHead.z);
                if (thLen > 1e-4f) { toHead.x /= thLen; toHead.y /= thLen; toHead.z /= thLen; }

                // Y local aponta ao longo da direção do feixe (do controle até o alvo)
                XrVector3f yLocal = dir;

                // X local aponta perpendicularmente ao raio e à linha de visão (billboard cilíndrico)
                XrVector3f xLocal = {
                    yLocal.y * toHead.z - yLocal.z * toHead.y,
                    yLocal.z * toHead.x - yLocal.x * toHead.z,
                    yLocal.x * toHead.y - yLocal.y * toHead.x
                };
                float xlLen = sqrtf(xLocal.x * xLocal.x + xLocal.y * xLocal.y + xLocal.z * xLocal.z);
                if (xlLen > 1e-4f) {
                    xLocal.x /= xlLen; xLocal.y /= xlLen; xLocal.z /= xlLen;
                } else {
                    XrVector3f up = (fabsf(yLocal.y) > 0.99f) ? XrVector3f{1.0f, 0.0f, 0.0f} : XrVector3f{0.0f, 1.0f, 0.0f};
                    xLocal = {
                        yLocal.y * up.z - yLocal.z * up.y,
                        yLocal.z * up.x - yLocal.x * up.z,
                        yLocal.x * up.y - yLocal.y * up.x
                    };
                    float xlLenFallback = sqrtf(xLocal.x * xLocal.x + xLocal.y * xLocal.y + xLocal.z * xLocal.z);
                    if (xlLenFallback > 1e-4f) {
                        xLocal.x /= xlLenFallback; xLocal.y /= xlLenFallback; xLocal.z /= xlLenFallback;
                    }
                }

                // Z local = normal da face do quad (aponta em direção ao observador)
                XrVector3f zLocal = {
                    xLocal.y * yLocal.z - xLocal.z * yLocal.y,
                    xLocal.z * yLocal.x - xLocal.x * yLocal.z,
                    xLocal.x * yLocal.y - xLocal.y * yLocal.x
                };

                Mat4 rotM{};
                rotM.m[0] = xLocal.x; rotM.m[1] = xLocal.y; rotM.m[2] = xLocal.z; rotM.m[3] = 0.0f;
                rotM.m[4] = yLocal.x; rotM.m[5] = yLocal.y; rotM.m[6] = yLocal.z; rotM.m[7] = 0.0f;
                rotM.m[8] = zLocal.x; rotM.m[9] = zLocal.y; rotM.m[10] = zLocal.z; rotM.m[11] = 0.0f;
                rotM.m[12] = 0.0f;    rotM.m[13] = 0.0f;    rotM.m[14] = 0.0f;     rotM.m[15] = 1.0f;

                beamQuad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                beamQuad.space = state.localSpace;
                beamQuad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                beamQuad.subImage.swapchain = state.beamSwapchain.handle;
                beamQuad.subImage.imageRect.offset = {0, 0};
                beamQuad.subImage.imageRect.extent = {32, 128};
                beamQuad.pose.position = mid;
                beamQuad.pose.orientation = QuatFromMat4(rotM);
                constexpr float kBeamThickness = 0.0015f; // 1.5mm de espessura (traço fino e elegante, correspondente à espessura original)
                beamQuad.size = {kBeamThickness, len};
                beamActive = true;
            }
        }

        // Retículo do Laser no topo de todos os painéis
        XrCompositionLayerQuad cursorQuad{XR_TYPE_COMPOSITION_LAYER_QUAD};
        cursorQuad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        cursorQuad.space = state.localSpace;
        cursorQuad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        cursorQuad.subImage.swapchain = state.cursorSwapchain.handle;
        cursorQuad.subImage.imageRect.offset = {0, 0};
        cursorQuad.subImage.imageRect.extent = {64, 64};
        cursorQuad.pose.position = state.cursorDotPos;
        // D-03 fix: O cursor herda a orientação do painel que está sendo
        // apontado. Sem isso, a orientação fixa (sceneYawOffset) diverge do
        // billboard dinâmico (uiYaw) do painel Home, causando deformação
        // perspectiva que estica o retículo verticalmente.
        if (state.lastHoverPanel == 1) {
            cursorQuad.pose.orientation = uiCylinder.pose.orientation;
        } else if (state.lastHoverPanel == 2) {
            cursorQuad.pose.orientation = controlsCylinder.pose.orientation;
        } else if (state.lastHoverPanel == 3) {
            cursorQuad.pose.orientation = modalQuad.pose.orientation;
        } else if (state.lastHoverPanel == 4) {
            cursorQuad.pose.orientation = g_browserCurvedGeometry.load() ? browserCylinder.pose.orientation : browserQuad.pose.orientation;
        } else {
            cursorQuad.pose.orientation = state.sceneOrientation;
        }
        cursorQuad.size = {0.025f, 0.025f}; // 2.5 cm diâmetro

        // MQSR Sharpening nos quads e cilindros de UI para dobrar o ganho de nitidez nas fontes
        XrCompositionLayerSettingsFB uiMqsr{XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB};
        XrCompositionLayerSettingsFB ctrlMqsr{XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB};
        XrCompositionLayerSettingsFB modalMqsr{XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB};
        XrCompositionLayerSettingsFB browserMqsr{XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB};
        if (state.supportsMqsr) {
            uiMqsr.layerFlags = XR_COMPOSITION_LAYER_SETTINGS_QUALITY_SHARPENING_BIT_FB;
            uiCylinder.next = &uiMqsr;
            ctrlMqsr.layerFlags = XR_COMPOSITION_LAYER_SETTINGS_QUALITY_SHARPENING_BIT_FB;
            controlsCylinder.next = &ctrlMqsr;
            modalMqsr.layerFlags = XR_COMPOSITION_LAYER_SETTINGS_QUALITY_SHARPENING_BIT_FB;
            modalQuad.next = &modalMqsr;
            // Only one of the two browser layers is submitted per frame, so they can share the struct.
            browserMqsr.layerFlags = XR_COMPOSITION_LAYER_SETTINGS_QUALITY_SHARPENING_BIT_FB;
            browserQuad.next = &browserMqsr;
            browserCylinder.next = &browserMqsr;
        }

        const vrplayer::PanelLayerFade uiFade =
            vrplayer::ResolvePanelLayerFade(state.uiAlpha, state.supportsColorScaleBias);
        const vrplayer::PanelLayerFade controlsFade =
            vrplayer::ResolvePanelLayerFade(state.controlsAlpha, state.supportsColorScaleBias);
        const vrplayer::PanelLayerFade modalFade =
            vrplayer::ResolvePanelLayerFade(state.modalAlpha, state.supportsColorScaleBias);
        XrCompositionLayerColorScaleBiasKHR uiColor{XR_TYPE_COMPOSITION_LAYER_COLOR_SCALE_BIAS_KHR};
        XrCompositionLayerColorScaleBiasKHR controlsColor{XR_TYPE_COMPOSITION_LAYER_COLOR_SCALE_BIAS_KHR};
        XrCompositionLayerColorScaleBiasKHR modalColor{XR_TYPE_COMPOSITION_LAYER_COLOR_SCALE_BIAS_KHR};
        auto chainFade = [&](XrCompositionLayerColorScaleBiasKHR& color, const vrplayer::PanelLayerFade& fade,
                             const void*& layerNext) {
            if (!state.supportsColorScaleBias) return;
            color.next = layerNext;
            color.colorScale = {1.0f, 1.0f, 1.0f, fade.colorScaleAlpha};
            color.colorBias = {0.0f, 0.0f, 0.0f, 0.0f};
            layerNext = &color;
        };
        chainFade(uiColor, uiFade, uiCylinder.next);
        chainFade(controlsColor, controlsFade, controlsCylinder.next);
        chainFade(modalColor, modalFade, modalQuad.next);

        // Direct video layers: one for mono content, one per eye for stereo content. The pose comes from the scene
        // transforms (bed mode, recenter, resize and grab), the same ones the eye buffer hole is drawn with.
        std::array<XrCompositionLayerQuad, kEyeCount> videoQuads{};
        std::array<XrCompositionLayerCylinderKHR, kEyeCount> videoCylinders{};
        std::array<XrCompositionLayerEquirect2KHR, kEyeCount> videoEquirects{};
        const bool equirectVideo = vrplayer::IsEquirectVideoLayerMode(layerSource.mode);
        std::array<XrCompositionLayerSettingsFB, kEyeCount> videoSettings{};
        if (useDirectVideo) {
            const VideoLayerState& videoLayer = state.videoLayer;
            const vrplayer::CurvedScreenParams curvedScreen =
                vrplayer::ComputeCurvedScreenParams(state.screenCurvature, state.screenScaleX, state.screenScaleY);
            for (uint32_t i = 0; i < videoLayer.chainCount; i++) {
                const EyeSwapchain& chain = videoLayer.chains[i];
                const XrEyeVisibility visibility = videoLayer.chainCount == 1 ? XR_EYE_VISIBILITY_BOTH
                                                   : (i == 0 ? XR_EYE_VISIBILITY_LEFT : XR_EYE_VISIBILITY_RIGHT);
                const XrSwapchainSubImage subImage{chain.handle, {{0, 0}, {chain.width, chain.height}}, 0};

                if (state.supportsMqsr) {
                    videoSettings[i] = {XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB};
                    videoSettings[i].layerFlags = XR_COMPOSITION_LAYER_SETTINGS_QUALITY_SUPER_SAMPLING_BIT_FB |
                                                  XR_COMPOSITION_LAYER_SETTINGS_QUALITY_SHARPENING_BIT_FB;
                }
                const void* settingsChain = state.supportsMqsr ? &videoSettings[i] : nullptr;

                if (equirectVideo) {
                    // Same orientation as the eye-buffer sphere, whose U = 0.5 faces -Z. Radius 0 is an infinite
                    // sphere, matching a mesh that follows the head. The photo sphere takes no metadata yaw.
                    const Mat4 sphereRotation =
                        photoShown ? state.sceneOrientationMatrix
                        : state.bedModeEnabled
                            ? Mat4Multiply(state.sceneOrientationMatrix, Mat4RotationY(state.videoSphereYawOffset))
                            : Mat4RotationY(state.sceneYawOffset + state.videoSphereYawOffset);
                    const vrplayer::EquirectLayerAngles angles = vrplayer::ComputeEquirectLayerAngles(layerSource.mode);
                    XrCompositionLayerEquirect2KHR& equirect = videoEquirects[i];
                    equirect = {XR_TYPE_COMPOSITION_LAYER_EQUIRECT2_KHR};
                    equirect.next = settingsChain;
                    equirect.space = state.localSpace;
                    equirect.eyeVisibility = visibility;
                    equirect.subImage = subImage;
                    equirect.pose.position = headCenter;
                    equirect.pose.orientation = QuatFromMat4(sphereRotation);
                    equirect.radius = 0.0f;
                    equirect.centralHorizontalAngle = angles.centralHorizontal;
                    equirect.upperVerticalAngle = angles.upperVertical;
                    equirect.lowerVerticalAngle = angles.lowerVertical;
                } else if (curvedLayer) {
                    // The cylinder is centered on its axis, one radius behind the screen apex along the screen normal
                    // (the mesh curves towards +Z from the apex at the origin).
                    XrCompositionLayerCylinderKHR& cylinder = videoCylinders[i];
                    cylinder = {XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR};
                    cylinder.next = settingsChain;
                    cylinder.space = state.localSpace;
                    cylinder.eyeVisibility = visibility;
                    cylinder.subImage = subImage;
                    cylinder.pose.position = Vec3Add(
                        scene.screenCenter,
                        vrplayer::Mat4TransformVector(scene.screenModelNoScale, {0.0f, 0.0f, curvedScreen.radius}));
                    cylinder.pose.orientation = scene.screenOrientation;
                    cylinder.radius = curvedScreen.radius;
                    cylinder.centralAngle = curvedScreen.centralAngle;
                    cylinder.aspectRatio = curvedScreen.arcLength / curvedScreen.height;
                } else {
                    XrCompositionLayerQuad& quad = videoQuads[i];
                    quad = {XR_TYPE_COMPOSITION_LAYER_QUAD};
                    quad.next = settingsChain;
                    quad.space = state.localSpace;
                    quad.eyeVisibility = visibility;
                    quad.subImage = subImage;
                    quad.pose.orientation = scene.screenOrientation;
                    if (photoShown) {
                        // Pan moves the photo within the screen plane, as Mat4Translation does in its eye-buffer model.
                        quad.pose.position = Vec3Add(
                            scene.screenCenter,
                            vrplayer::Mat4TransformVector(scene.screenModelNoScale,
                                                          {photoPlacement.offsetX, photoPlacement.offsetY, 0.0f}));
                        quad.size = {photoPlacement.width, photoPlacement.height};
                    } else {
                        quad.pose.position = scene.screenCenter;
                        quad.size = {state.screenScaleX, state.screenScaleY};
                    }
                }
            }
        }

        // Fase 0.3 Seção 2: passthrough é o PRIMEIRO layer (fundo), antes do
        // projection. Só entra quando a layer está efetivamente resumed.
        if (!introActive && state.passthroughActive && state.passthroughLayer != XR_NULL_HANDLE) {
            passthroughLayerComp.flags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            passthroughLayerComp.space = XR_NULL_HANDLE; // não usado p/ RECONSTRUCTION
            passthroughLayerComp.layerHandle = state.passthroughLayer;
            submitLayer(&passthroughLayerComp);
        }

        if (useDirectVideo && !introActive) {
            for (uint32_t i = 0; i < state.videoLayer.chainCount; i++) {
                if (equirectVideo) {
                    submitLayer(&videoEquirects[i]);
                } else if (curvedLayer) {
                    submitLayer(&videoCylinders[i]);
                } else {
                    submitLayer(&videoQuads[i]);
                }
            }
        }

        submitLayer(&projectionLayer);

        // UI panels go back to front, as UpdateInteraction picks them (see vrplayer::OrderPanelsBackToFront).
        const vrplayer::PerPanel distanceToHead = PanelDistancesToHead(scene, headCenter);
        vrplayer::PerPanel drawnDistance;
        if (state.uiHasFrame && uiFade.submit) {
            drawnDistance.ui = distanceToHead.ui;
        }
        if (!introActive && state.browserHasFrame && state.browserActive) {
            drawnDistance.browser = distanceToHead.browser;
        }
        if (!introActive && state.controlsHasFrame && controlsFade.submit) {
            drawnDistance.controls = distanceToHead.controls;
        }
        if (!introActive && state.modalHasFrame && modalFade.submit) {
            drawnDistance.modal = distanceToHead.modal;
        }
        const vrplayer::PanelLayerOrder panelOrder = vrplayer::OrderPanelsBackToFront(
            drawnDistance, state.modalDocked ? vrplayer::Panel::None : vrplayer::Panel::Modal);
        for (std::size_t i = 0; i < panelOrder.count; i++) {
            switch (panelOrder.backToFront[i]) {
                case vrplayer::Panel::Ui:
                    submitLayer(&uiCylinder);
                    break;
                case vrplayer::Panel::Browser:
                    if (g_browserCurvedGeometry.load()) {
                        submitLayer(&browserCylinder);
                    } else {
                        submitLayer(&browserQuad);
                    }
                    break;
                case vrplayer::Panel::Controls:
                    submitLayer(&controlsCylinder);
                    break;
                case vrplayer::Panel::Modal:
                    submitLayer(&modalQuad);
                    break;
                default:
                    break;
            }
        }
        if (beamActive) {
            submitLayer(&beamQuad);
        }
        if (state.cursorDotVisible && state.hasRay) {
            submitLayer(&cursorQuad);
        }
    }

    XrFrameEndInfo endFrameInfo{XR_TYPE_FRAME_END_INFO};
    endFrameInfo.displayTime           = frameState.predictedDisplayTime;
    endFrameInfo.environmentBlendMode  = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    endFrameInfo.layerCount            = layerCount;
    endFrameInfo.layers                = layerCount > 0 ? layers : nullptr;
    OXR(xrEndFrame(state.session, &endFrameInfo));

    state.currentFrameIndex = (state.currentFrameIndex + 1) % AppState::kMaxFramesInFlight;
}

void HandleAppCmd(android_app* app, int32_t cmd) {
    AppState& state = *reinterpret_cast<AppState*>(app->userData);
    switch (cmd) {
        case APP_CMD_RESUME:
            state.resumed = true;
            break;
        case APP_CMD_PAUSE:
            state.resumed = false;
            break;
        case APP_CMD_DESTROY:
            state.requestExit = true;
            break;
        default:
            break;
    }
}

// C-05: Se a activity não está resumed, bloqueia indefinidamente (-1).
// Se está resumed mas a sessão OpenXR ainda não está rodando, usa timeout moderado de 20ms
// para não girar a CPU a 100% enquanto continua sondando eventos OpenXR.
// Com sessão rodando, timeout 0 para processar eventos sem travar a renderização.
void PollAndroidEvents(AppState& state) {
    for (;;) {
        int events = 0;
        android_poll_source* source = nullptr;
        const int timeoutMs = (!state.resumed && state.app->destroyRequested == 0)
            ? -1
            : ((!state.sessionRunning && state.app->destroyRequested == 0) ? 20 : 0);
        if (ALooper_pollOnce(timeoutMs, nullptr, &events, reinterpret_cast<void**>(&source)) < 0) {
            break;
        }
        if (source != nullptr) {
            source->process(state.app, source);
        }
    }
}

// The UI Presentation exists long before the headset shows any frame (system splash,
// headset asleep after `make deploy`), so the intro waits for this signal to start.
static void NotifyKotlinSessionFocused(AppState& state) {
    android_app* app = state.app;
    if (!app || !app->activity || !app->activity->vm) return;

    JNIEnv* env = nullptr;
    bool attached = false;
    if (app->activity->vm->GetEnv((void**)&env, JNI_VERSION_1_6) == JNI_EDETACHED) {
        app->activity->vm->AttachCurrentThread(&env, nullptr);
        attached = true;
    }
    if (env) {
        jobject activityObj = app->activity->clazz;
        jclass vrActivityClass = env->GetObjectClass(activityObj);
        jmethodID onFocused = env->GetStaticMethodID(
            vrActivityClass, "onXrSessionFocused", "(Lcom/tucavr/VRActivity;)V");
        if (onFocused) {
            env->CallStaticVoidMethod(vrActivityClass, onFocused, activityObj);
        } else {
            env->ExceptionClear();
            LOGE("onXrSessionFocused NOT FOUND");
        }
        env->DeleteLocalRef(vrActivityClass);
    }
    if (attached) {
        app->activity->vm->DetachCurrentThread();
    }
}

void PollXrEvents(AppState& state) {
    for (;;) {
        XrEventDataBuffer eventBuffer{XR_TYPE_EVENT_DATA_BUFFER};
        if (xrPollEvent(state.instance, &eventBuffer) != XR_SUCCESS) break;

        if (eventBuffer.type == XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING) {
            // Recenter disparado pelo sistema (ex.: long-press no botao
            // Oculus). Sinaliza para RenderFrame recalibrar a cena inteira
            // no proximo frame, com a HeadPose fresca daquele frame — nao
            // aqui, onde a pose ja pode estar desatualizada. Mesma logica
            // do AppHandleEvent do caminho GLES (vr_player_app.cpp).
            state.needsOsRecenter = true;
            LOGI("Estagio Camera: OS Recenter event recebido. Agendando reset para o proximo frame.");
        } else if (eventBuffer.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            const auto* event = reinterpret_cast<XrEventDataSessionStateChanged*>(&eventBuffer);
            LOGI("Estado da sessao OpenXR mudou para %d", event->state);

            switch (event->state) {
                case XR_SESSION_STATE_FOCUSED:
                    if (!state.hasBeenFocusedOnce) {
                        state.hasBeenFocusedOnce = true;
                        state.needsOsRecenter = true;
                    }
                    on_app_focus_gained();
                    NotifyKotlinSessionFocused(state);
                    break;
                case XR_SESSION_STATE_READY: {
                    XrSessionBeginInfo beginInfo{XR_TYPE_SESSION_BEGIN_INFO};
                    beginInfo.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                    OXR(xrBeginSession(state.session, &beginInfo));
                    AttachInputsToSession(state);
                    state.sessionRunning = true;
                    // No frames ran while the session was stopped: without this, the first frame
                    // after resuming would measure the whole pause as one frame (freeze, bucket 7).
                    state.lastPredictedDisplayTime = 0;
                    break;
                }
                case XR_SESSION_STATE_STOPPING:
                    // F0: Notifica a perda de foco ANTES de xrEndSession para pausar a reprodução
                    on_app_focus_lost();
                    OXR(xrEndSession(state.session));
                    state.sessionRunning = false;
                    InvalidateVideoLayerImages(state);
                    break;
                case XR_SESSION_STATE_EXITING:
                case XR_SESSION_STATE_LOSS_PENDING:
                    state.requestExit = true;
                    break;
                default:
                    break;
            }
        } else if (eventBuffer.type == XR_TYPE_EVENT_DATA_DISPLAY_REFRESH_RATE_CHANGED_FB) {
            // P-01: mudanca de taxa iniciada pelo sistema (fora de qualquer pedido do app) —
            // sem este ramo o app nunca ficava sabendo.
            const auto* event = reinterpret_cast<const XrEventDataDisplayRefreshRateChangedFB*>(&eventBuffer);
            state.displayRefreshRate = event->toDisplayRefreshRate;
            LOGI("VRPlayerAppVK: refresh rate mudou (evento do sistema) %.1fHz -> %.1fHz",
                event->fromDisplayRefreshRate, event->toDisplayRefreshRate);
        }
    }
}

// C-03: Desmonta ordenadamente todos os 41 recursos Vulkan filhos e os 3 AImageReaders
void DestroyAppResources(AppState& state) {
    if (state.vkDevice == VK_NULL_HANDLE) return;

    // 1. Limpar cache de frames de vídeo (YCbCr)
    ClearVideoImageCache(state);
    ClearVideoImageCache(state, state.second.imageCache);

    // Modo Ambiente (halo de luz) — nao usa
    // nenhum handle de propriedade do video/UI, so os seus proprios.
    DestroyAmbientResources(state);
    DestroyLutResources(state);

    if (state.videoDescriptorPool != VK_NULL_HANDLE) {
        vkDestroyDescriptorPool(state.vkDevice, state.videoDescriptorPool, nullptr);
        state.videoDescriptorPool = VK_NULL_HANDLE;
    }
    if (state.videoPipeline != VK_NULL_HANDLE) {
        vkDestroyPipeline(state.vkDevice, state.videoPipeline, nullptr);
        state.videoPipeline = VK_NULL_HANDLE;
    }
    if (state.videoPipelineLayout != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(state.vkDevice, state.videoPipelineLayout, nullptr);
        state.videoPipelineLayout = VK_NULL_HANDLE;
    }
    if (state.videoDescriptorSetLayout != VK_NULL_HANDLE) {
        vkDestroyDescriptorSetLayout(state.vkDevice, state.videoDescriptorSetLayout, nullptr);
        state.videoDescriptorSetLayout = VK_NULL_HANDLE;
    }
    if (state.videoSampler != VK_NULL_HANDLE) {
        vkDestroySampler(state.vkDevice, state.videoSampler, nullptr);
        state.videoSampler = VK_NULL_HANDLE;
    }
    if (state.ycbcrConversion != VK_NULL_HANDLE) {
        auto pfnDestroyYcbcrConversion = reinterpret_cast<PFN_vkDestroySamplerYcbcrConversion>(
            vkGetDeviceProcAddr(state.vkDevice, "vkDestroySamplerYcbcrConversion"));
        if (pfnDestroyYcbcrConversion) {
            pfnDestroyYcbcrConversion(state.vkDevice, state.ycbcrConversion, nullptr);
        }
        state.ycbcrConversion = VK_NULL_HANDLE;
    }
    if (state.videoVertexBuffer != VK_NULL_HANDLE) {
        vkDestroyBuffer(state.vkDevice, state.videoVertexBuffer, nullptr);
        state.videoVertexBuffer = VK_NULL_HANDLE;
    }
    if (state.videoVertexMemory != VK_NULL_HANDLE) {
        vkFreeMemory(state.vkDevice, state.videoVertexMemory, nullptr);
        state.videoVertexMemory = VK_NULL_HANDLE;
    }
    if (state.curvedVideoVertexBuffer != VK_NULL_HANDLE) {
        vkDestroyBuffer(state.vkDevice, state.curvedVideoVertexBuffer, nullptr);
        state.curvedVideoVertexBuffer = VK_NULL_HANDLE;
    }
    if (state.curvedVideoVertexMemory != VK_NULL_HANDLE) {
        vkFreeMemory(state.vkDevice, state.curvedVideoVertexMemory, nullptr);
        state.curvedVideoVertexMemory = VK_NULL_HANDLE;
    }

    // 2. Recursos do Beam
    if (state.beamPipeline != VK_NULL_HANDLE) {
        vkDestroyPipeline(state.vkDevice, state.beamPipeline, nullptr);
        state.beamPipeline = VK_NULL_HANDLE;
    }
    state.beamPipelineLayout = VK_NULL_HANDLE; // Reusa pipelineLayout, não destruir separadamente
    if (state.beamVertexBuffer != VK_NULL_HANDLE) {
        vkDestroyBuffer(state.vkDevice, state.beamVertexBuffer, nullptr);
        state.beamVertexBuffer = VK_NULL_HANDLE;
    }
    if (state.beamVertexMemory != VK_NULL_HANDLE) {
        vkFreeMemory(state.vkDevice, state.beamVertexMemory, nullptr);
        state.beamVertexMemory = VK_NULL_HANDLE;
    }

    // 3. Feedback overlay
    if (state.feedbackPipeline != VK_NULL_HANDLE) {
        vkDestroyPipeline(state.vkDevice, state.feedbackPipeline, nullptr);
        state.feedbackPipeline = VK_NULL_HANDLE;
    }
    if (state.feedbackVertexBuffer != VK_NULL_HANDLE) {
        vkDestroyBuffer(state.vkDevice, state.feedbackVertexBuffer, nullptr);
        state.feedbackVertexBuffer = VK_NULL_HANDLE;
    }
    if (state.feedbackVertexMemory != VK_NULL_HANDLE) {
        vkFreeMemory(state.vkDevice, state.feedbackVertexMemory, nullptr);
        state.feedbackVertexMemory = VK_NULL_HANDLE;
    }

    // 4. Scrub overlay
    if (state.scrubOverlayDescriptorPool != VK_NULL_HANDLE) {
        vkDestroyDescriptorPool(state.vkDevice, state.scrubOverlayDescriptorPool, nullptr);
        state.scrubOverlayDescriptorPool = VK_NULL_HANDLE;
    }
    if (state.scrubOverlayImageView != VK_NULL_HANDLE) {
        vkDestroyImageView(state.vkDevice, state.scrubOverlayImageView, nullptr);
        state.scrubOverlayImageView = VK_NULL_HANDLE;
    }
    if (state.scrubOverlayImage != VK_NULL_HANDLE) {
        vkDestroyImage(state.vkDevice, state.scrubOverlayImage, nullptr);
        state.scrubOverlayImage = VK_NULL_HANDLE;
    }
    if (state.scrubOverlayImageMemory != VK_NULL_HANDLE) {
        vkFreeMemory(state.vkDevice, state.scrubOverlayImageMemory, nullptr);
        state.scrubOverlayImageMemory = VK_NULL_HANDLE;
    }
    state.scrubOverlayReady = false;

    // 5. Text/ASS rasterized subtitle texture
    if (state.textSubtitleDescriptorPool != VK_NULL_HANDLE) {
        vkDestroyDescriptorPool(state.vkDevice, state.textSubtitleDescriptorPool, nullptr);
        state.textSubtitleDescriptorPool = VK_NULL_HANDLE;
        state.textSubtitleDescriptorSet = VK_NULL_HANDLE;
    }
    if (state.textSubtitleImageView != VK_NULL_HANDLE) {
        vkDestroyImageView(state.vkDevice, state.textSubtitleImageView, nullptr);
        state.textSubtitleImageView = VK_NULL_HANDLE;
    }
    if (state.textSubtitleImage != VK_NULL_HANDLE) {
        vkDestroyImage(state.vkDevice, state.textSubtitleImage, nullptr);
        state.textSubtitleImage = VK_NULL_HANDLE;
    }
    if (state.textSubtitleImageMemory != VK_NULL_HANDLE) {
        vkFreeMemory(state.vkDevice, state.textSubtitleImageMemory, nullptr);
        state.textSubtitleImageMemory = VK_NULL_HANDLE;
    }
    state.textSubtitleReady = false;
    state.textSubtitleVisible = false;
    state.uploadedTextSubtitleKey.clear();

    // 5.1 Legendas PGS (Fase 0.3 T7.4)
    if (state.pgsSubtitleDescriptorPool != VK_NULL_HANDLE) {
        vkDestroyDescriptorPool(state.vkDevice, state.pgsSubtitleDescriptorPool, nullptr);
        state.pgsSubtitleDescriptorPool = VK_NULL_HANDLE;
        state.pgsSubtitleDescriptorSet = VK_NULL_HANDLE;
    }
    if (state.pgsSubtitleImageView != VK_NULL_HANDLE) {
        vkDestroyImageView(state.vkDevice, state.pgsSubtitleImageView, nullptr);
        state.pgsSubtitleImageView = VK_NULL_HANDLE;
    }
    if (state.pgsSubtitleImage != VK_NULL_HANDLE) {
        vkDestroyImage(state.vkDevice, state.pgsSubtitleImage, nullptr);
        state.pgsSubtitleImage = VK_NULL_HANDLE;
    }
    if (state.pgsSubtitleImageMemory != VK_NULL_HANDLE) {
        vkFreeMemory(state.vkDevice, state.pgsSubtitleImageMemory, nullptr);
        state.pgsSubtitleImageMemory = VK_NULL_HANDLE;
    }
    state.pgsSubtitleReady = false;

    // 6. Pipelines estéreo, esfera 360/180 e cubemap/EAC
    DestroyStereoPipelines(state);

    // Fase 0.3 Seção 8: Pipelines e recursos de foto estática (T8.3, T8.4)
    DestroyPhotoTexture(state);
    if (state.photoStereoFlatPipeline != VK_NULL_HANDLE) {
        vkDestroyPipeline(state.vkDevice, state.photoStereoFlatPipeline, nullptr);
        state.photoStereoFlatPipeline = VK_NULL_HANDLE;
    }
    if (state.photoStereoPipeline != VK_NULL_HANDLE) {
        vkDestroyPipeline(state.vkDevice, state.photoStereoPipeline, nullptr);
        state.photoStereoPipeline = VK_NULL_HANDLE;
    }
    if (state.photoPipelineLayout != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(state.vkDevice, state.photoPipelineLayout, nullptr);
        state.photoPipelineLayout = VK_NULL_HANDLE;
    }
    if (state.photoDescriptorPool != VK_NULL_HANDLE) {
        vkDestroyDescriptorPool(state.vkDevice, state.photoDescriptorPool, nullptr);
        state.photoDescriptorPool = VK_NULL_HANDLE;
    }
    if (state.photoDescriptorSetLayout != VK_NULL_HANDLE) {
        vkDestroyDescriptorSetLayout(state.vkDevice, state.photoDescriptorSetLayout, nullptr);
        state.photoDescriptorSetLayout = VK_NULL_HANDLE;
    }
    if (state.photoSampler != VK_NULL_HANDLE) {
        vkDestroySampler(state.vkDevice, state.photoSampler, nullptr);
        state.photoSampler = VK_NULL_HANDLE;
    }
    if (state.sphereIndexBuffer != VK_NULL_HANDLE) {
        vkDestroyBuffer(state.vkDevice, state.sphereIndexBuffer, nullptr);
        state.sphereIndexBuffer = VK_NULL_HANDLE;
    }
    if (state.sphereIndexMemory != VK_NULL_HANDLE) {
        vkFreeMemory(state.vkDevice, state.sphereIndexMemory, nullptr);
        state.sphereIndexMemory = VK_NULL_HANDLE;
    }
    if (state.sphereVertexBuffer != VK_NULL_HANDLE) {
        vkDestroyBuffer(state.vkDevice, state.sphereVertexBuffer, nullptr);
        state.sphereVertexBuffer = VK_NULL_HANDLE;
    }
    if (state.sphereVertexMemory != VK_NULL_HANDLE) {
        vkFreeMemory(state.vkDevice, state.sphereVertexMemory, nullptr);
        state.sphereVertexMemory = VK_NULL_HANDLE;
    }
    DestroyFisheyeGeometry(state);

    // 7. UI / Controles / Modal (Pipelines, descritores, imagens)
    if (state.uiPipeline != VK_NULL_HANDLE) {
        vkDestroyPipeline(state.vkDevice, state.uiPipeline, nullptr);
        state.uiPipeline = VK_NULL_HANDLE;
    }
    if (state.uiPipelineLayout != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(state.vkDevice, state.uiPipelineLayout, nullptr);
        state.uiPipelineLayout = VK_NULL_HANDLE;
    }
    if (state.uiDescriptorPool != VK_NULL_HANDLE) {
        vkDestroyDescriptorPool(state.vkDevice, state.uiDescriptorPool, nullptr);
        state.uiDescriptorPool = VK_NULL_HANDLE;
    }
    if (state.uiDescriptorSetLayout != VK_NULL_HANDLE) {
        vkDestroyDescriptorSetLayout(state.vkDevice, state.uiDescriptorSetLayout, nullptr);
        state.uiDescriptorSetLayout = VK_NULL_HANDLE;
    }
    if (state.uiSampler != VK_NULL_HANDLE) {
        vkDestroySampler(state.vkDevice, state.uiSampler, nullptr);
        state.uiSampler = VK_NULL_HANDLE;
    }

    if (state.uiImageView != VK_NULL_HANDLE) {
        vkDestroyImageView(state.vkDevice, state.uiImageView, nullptr);
        state.uiImageView = VK_NULL_HANDLE;
    }
    if (state.uiImage != VK_NULL_HANDLE) {
        vkDestroyImage(state.vkDevice, state.uiImage, nullptr);
        state.uiImage = VK_NULL_HANDLE;
    }
    if (state.uiImageMemory != VK_NULL_HANDLE) {
        vkFreeMemory(state.vkDevice, state.uiImageMemory, nullptr);
        state.uiImageMemory = VK_NULL_HANDLE;
    }

    if (state.controlsImageView != VK_NULL_HANDLE) {
        vkDestroyImageView(state.vkDevice, state.controlsImageView, nullptr);
        state.controlsImageView = VK_NULL_HANDLE;
    }
    if (state.controlsImage != VK_NULL_HANDLE) {
        vkDestroyImage(state.vkDevice, state.controlsImage, nullptr);
        state.controlsImage = VK_NULL_HANDLE;
    }
    if (state.controlsImageMemory != VK_NULL_HANDLE) {
        vkFreeMemory(state.vkDevice, state.controlsImageMemory, nullptr);
        state.controlsImageMemory = VK_NULL_HANDLE;
    }

    if (state.modalImageView != VK_NULL_HANDLE) {
        vkDestroyImageView(state.vkDevice, state.modalImageView, nullptr);
        state.modalImageView = VK_NULL_HANDLE;
    }
    if (state.modalImage != VK_NULL_HANDLE) {
        vkDestroyImage(state.vkDevice, state.modalImage, nullptr);
        state.modalImage = VK_NULL_HANDLE;
    }
    if (state.modalImageMemory != VK_NULL_HANDLE) {
        vkFreeMemory(state.vkDevice, state.modalImageMemory, nullptr);
        state.modalImageMemory = VK_NULL_HANDLE;
    }

    // Limpar cache de AHardwareBuffers importados para UI (R-06)
    for (auto& pair : state.uiHwbCache) {
        if (pair.second.image != VK_NULL_HANDLE) vkDestroyImage(state.vkDevice, pair.second.image, nullptr);
        if (pair.second.memory != VK_NULL_HANDLE) vkFreeMemory(state.vkDevice, pair.second.memory, nullptr);
    }
    state.uiHwbCache.clear();

    // 8. Quad vertex buffer & Base pipeline
    if (state.quadVertexBuffer != VK_NULL_HANDLE) {
        vkDestroyBuffer(state.vkDevice, state.quadVertexBuffer, nullptr);
        state.quadVertexBuffer = VK_NULL_HANDLE;
    }
    if (state.quadVertexMemory != VK_NULL_HANDLE) {
        vkFreeMemory(state.vkDevice, state.quadVertexMemory, nullptr);
        state.quadVertexMemory = VK_NULL_HANDLE;
    }
    if (state.pipeline != VK_NULL_HANDLE) {
        vkDestroyPipeline(state.vkDevice, state.pipeline, nullptr);
        state.pipeline = VK_NULL_HANDLE;
    }
    if (state.pipelineLayout != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(state.vkDevice, state.pipelineLayout, nullptr);
        state.pipelineLayout = VK_NULL_HANDLE;
    }

    // Direct video layer: swapchains, conversion pass and hole pipeline
    DestroyVideoLayerResources(state);

    // 9. Framebuffers e ImageViews dos olhos (e Depth / MSAA buffers)
    for (auto& eyeChain : state.eyes) {
        for (auto framebuffer : eyeChain.framebuffers) {
            if (framebuffer != VK_NULL_HANDLE) {
                vkDestroyFramebuffer(state.vkDevice, framebuffer, nullptr);
            }
        }
        eyeChain.framebuffers.clear();
        for (auto msaaImageView : eyeChain.msaaColorImageViews) {
            if (msaaImageView != VK_NULL_HANDLE) {
                vkDestroyImageView(state.vkDevice, msaaImageView, nullptr);
            }
        }
        eyeChain.msaaColorImageViews.clear();
        for (auto msaaImage : eyeChain.msaaColorImages) {
            if (msaaImage != VK_NULL_HANDLE) {
                vkDestroyImage(state.vkDevice, msaaImage, nullptr);
            }
        }
        eyeChain.msaaColorImages.clear();
        for (auto msaaMemory : eyeChain.msaaColorMemories) {
            if (msaaMemory != VK_NULL_HANDLE) {
                vkFreeMemory(state.vkDevice, msaaMemory, nullptr);
            }
        }
        eyeChain.msaaColorMemories.clear();
        for (auto depthImageView : eyeChain.depthImageViews) {
            if (depthImageView != VK_NULL_HANDLE) {
                vkDestroyImageView(state.vkDevice, depthImageView, nullptr);
            }
        }
        eyeChain.depthImageViews.clear();
        for (auto depthImage : eyeChain.depthImages) {
            if (depthImage != VK_NULL_HANDLE) {
                vkDestroyImage(state.vkDevice, depthImage, nullptr);
            }
        }
        eyeChain.depthImages.clear();
        for (auto depthMemory : eyeChain.depthMemories) {
            if (depthMemory != VK_NULL_HANDLE) {
                vkFreeMemory(state.vkDevice, depthMemory, nullptr);
            }
        }
        eyeChain.depthMemories.clear();
        for (auto imageView : eyeChain.imageViews) {
            if (imageView != VK_NULL_HANDLE) {
                vkDestroyImageView(state.vkDevice, imageView, nullptr);
            }
        }
        eyeChain.imageViews.clear();
        for (auto fdmImageView : eyeChain.fdmImageViews) {
            if (fdmImageView != VK_NULL_HANDLE) {
                vkDestroyImageView(state.vkDevice, fdmImageView, nullptr);
            }
        }
        eyeChain.fdmImageViews.clear();
        eyeChain.fdmImages.clear();
        eyeChain.hasFdm = false;
    }

    // 10. Recursos de Ambiente Virtual 3D
    DestroyEnvironmentTextures(state);
    if (state.envTexturePool != VK_NULL_HANDLE) {
        vkDestroyDescriptorPool(state.vkDevice, state.envTexturePool, nullptr);
        state.envTexturePool = VK_NULL_HANDLE;
    }
    if (state.envTextureSetLayout != VK_NULL_HANDLE) {
        vkDestroyDescriptorSetLayout(state.vkDevice, state.envTextureSetLayout, nullptr);
        state.envTextureSetLayout = VK_NULL_HANDLE;
    }
    if (state.envTextureSampler != VK_NULL_HANDLE) {
        vkDestroySampler(state.vkDevice, state.envTextureSampler, nullptr);
        state.envTextureSampler = VK_NULL_HANDLE;
    }
    if (state.envSceneDescriptorPool != VK_NULL_HANDLE) {
        vkDestroyDescriptorPool(state.vkDevice, state.envSceneDescriptorPool, nullptr);
        state.envSceneDescriptorPool = VK_NULL_HANDLE;
    }
    if (state.envSceneSetLayout != VK_NULL_HANDLE) {
        vkDestroyDescriptorSetLayout(state.vkDevice, state.envSceneSetLayout, nullptr);
        state.envSceneSetLayout = VK_NULL_HANDLE;
    }
    if (state.envSceneUboMapped != nullptr && state.envSceneUboMemory != VK_NULL_HANDLE) {
        vkUnmapMemory(state.vkDevice, state.envSceneUboMemory);
        state.envSceneUboMapped = nullptr;
    }
    if (state.envSceneUboBuffer != VK_NULL_HANDLE) {
        vkDestroyBuffer(state.vkDevice, state.envSceneUboBuffer, nullptr);
        state.envSceneUboBuffer = VK_NULL_HANDLE;
    }
    if (state.envSceneUboMemory != VK_NULL_HANDLE) {
        vkFreeMemory(state.vkDevice, state.envSceneUboMemory, nullptr);
        state.envSceneUboMemory = VK_NULL_HANDLE;
    }
    if (state.envBlackView != VK_NULL_HANDLE) {
        vkDestroyImageView(state.vkDevice, state.envBlackView, nullptr);
        state.envBlackView = VK_NULL_HANDLE;
    }
    if (state.envBlackImage != VK_NULL_HANDLE) {
        vkDestroyImage(state.vkDevice, state.envBlackImage, nullptr);
        state.envBlackImage = VK_NULL_HANDLE;
    }
    if (state.envBlackMemory != VK_NULL_HANDLE) {
        vkFreeMemory(state.vkDevice, state.envBlackMemory, nullptr);
        state.envBlackMemory = VK_NULL_HANDLE;
    }
    if (state.envPipelineDoubleSided != VK_NULL_HANDLE) {
        vkDestroyPipeline(state.vkDevice, state.envPipelineDoubleSided, nullptr);
        state.envPipelineDoubleSided = VK_NULL_HANDLE;
    }
    if (state.envPipeline != VK_NULL_HANDLE) {
        vkDestroyPipeline(state.vkDevice, state.envPipeline, nullptr);
        state.envPipeline = VK_NULL_HANDLE;
    }
    if (state.envPipelineLayout != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(state.vkDevice, state.envPipelineLayout, nullptr);
        state.envPipelineLayout = VK_NULL_HANDLE;
    }
    if (state.envVertexBuffer != VK_NULL_HANDLE) {
        vkDestroyBuffer(state.vkDevice, state.envVertexBuffer, nullptr);
        state.envVertexBuffer = VK_NULL_HANDLE;
    }
    if (state.envVertexMemory != VK_NULL_HANDLE) {
        vkFreeMemory(state.vkDevice, state.envVertexMemory, nullptr);
        state.envVertexMemory = VK_NULL_HANDLE;
    }
    if (state.envIndexBuffer != VK_NULL_HANDLE) {
        vkDestroyBuffer(state.vkDevice, state.envIndexBuffer, nullptr);
        state.envIndexBuffer = VK_NULL_HANDLE;
    }
    if (state.envIndexMemory != VK_NULL_HANDLE) {
        vkFreeMemory(state.vkDevice, state.envIndexMemory, nullptr);
        state.envIndexMemory = VK_NULL_HANDLE;
    }
    state.envIndexCount = 0;
    state.envMeshLoaded = false;

    // 11. Recursos de Skybox Cósmico 360, Partículas e Transição (Fase 0.5 §3)
    if (state.envWorkerThread.joinable()) {
        state.envWorkerThread.join();
    }
    if (state.envFadePipeline != VK_NULL_HANDLE) {
        vkDestroyPipeline(state.vkDevice, state.envFadePipeline, nullptr);
        state.envFadePipeline = VK_NULL_HANDLE;
    }
    DestroyParticlesResources(state);
    DestroyEnvironmentSkybox(state);
    if (state.skyboxPipeline != VK_NULL_HANDLE) {
        vkDestroyPipeline(state.vkDevice, state.skyboxPipeline, nullptr);
        state.skyboxPipeline = VK_NULL_HANDLE;
    }
    if (state.skyboxPipelineLayout != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(state.vkDevice, state.skyboxPipelineLayout, nullptr);
        state.skyboxPipelineLayout = VK_NULL_HANDLE;
    }
    if (state.skyboxDescriptorPool != VK_NULL_HANDLE) {
        vkDestroyDescriptorPool(state.vkDevice, state.skyboxDescriptorPool, nullptr);
        state.skyboxDescriptorPool = VK_NULL_HANDLE;
    }
    if (state.skyboxDescriptorSetLayout != VK_NULL_HANDLE) {
        vkDestroyDescriptorSetLayout(state.vkDevice, state.skyboxDescriptorSetLayout, nullptr);
        state.skyboxDescriptorSetLayout = VK_NULL_HANDLE;
    }
    if (state.skyboxSampler != VK_NULL_HANDLE) {
        vkDestroySampler(state.vkDevice, state.skyboxSampler, nullptr);
        state.skyboxSampler = VK_NULL_HANDLE;
    }

    if (state.queryPool != VK_NULL_HANDLE) {
        vkDestroyQueryPool(state.vkDevice, state.queryPool, nullptr);
        state.queryPool = VK_NULL_HANDLE;
    }
    for (uint32_t f = 0; f < AppState::kMaxFramesInFlight; f++) {
        if (state.inFlightFences[f] != VK_NULL_HANDLE) {
            vkDestroyFence(state.vkDevice, state.inFlightFences[f], nullptr);
            state.inFlightFences[f] = VK_NULL_HANDLE;
        }
    }
    if (state.renderPass != VK_NULL_HANDLE) {
        vkDestroyRenderPass(state.vkDevice, state.renderPass, nullptr);
        state.renderPass = VK_NULL_HANDLE;
    }
    if (state.vkCommandPool != VK_NULL_HANDLE) {
        vkDestroyCommandPool(state.vkDevice, state.vkCommandPool, nullptr);
        state.vkCommandPool = VK_NULL_HANDLE;
    }
    if (state.foveationProfile != XR_NULL_HANDLE && state.pfnDestroyFoveationProfileFB != nullptr) {
        state.pfnDestroyFoveationProfileFB(state.foveationProfile);
        state.foveationProfile = XR_NULL_HANDLE;
    }

    // 10. AImageReaders (NDK) - deletados após recursos Vulkan estarem desfeitos
    // AImageReader_delete frees its acquired images, so the panels' pending ones must go first (the device is idle
    // here, so every copy fence has signaled).
    ReleaseCompletedPanelImages(state, state.uiPanelSwapchain);
    ReleaseCompletedPanelImages(state, state.controlsPanelSwapchain);
    ReleaseCompletedPanelImages(state, state.modalPanelSwapchain);
    ReleaseCompletedPanelImages(state, state.browserPanelSwapchain);
    if (state.uiImageReader != nullptr) {
        AImageReader_delete(state.uiImageReader);
        state.uiImageReader = nullptr;
    }
    if (state.controlsImageReader != nullptr) {
        AImageReader_delete(state.controlsImageReader);
        state.controlsImageReader = nullptr;
    }
    if (state.modalImageReader != nullptr) {
        AImageReader_delete(state.modalImageReader);
        state.modalImageReader = nullptr;
    }
    if (state.browserImageReader != nullptr) {
        AImageReader_delete(state.browserImageReader);
        state.browserImageReader = nullptr;
    }
}

} // namespace

void android_main(android_app* app) {
    // C-04: Reset defensivo de estado global na inicialização (cold start ou reabertura de processo em cache)
    reset_process_state();
    ResetGlobalState();

    AppState state;
    state.app = app;
    app->userData = &state;
    app->onAppCmd = HandleAppCmd;

    InitializeOpenXrLoader(state);
    CreateXrInstance(state);

    XrSystemGetInfo systemGetInfo{XR_TYPE_SYSTEM_GET_INFO};
    systemGetInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    OXR(xrGetSystem(state.instance, &systemGetInfo, &state.systemId));

    CreateVulkanInstanceAndDevice(state);

    XrGraphicsBindingVulkanKHR graphicsBinding{XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR};
    graphicsBinding.instance = state.vkInstance;
    graphicsBinding.physicalDevice = state.vkPhysicalDevice;
    graphicsBinding.device = state.vkDevice;
    graphicsBinding.queueFamilyIndex = state.vkQueueFamilyIndex;
    graphicsBinding.queueIndex = 0;

    XrSessionCreateInfo sessionCreateInfo{XR_TYPE_SESSION_CREATE_INFO};
    sessionCreateInfo.next = &graphicsBinding;
    sessionCreateInfo.systemId = state.systemId;
    OXR(xrCreateSession(state.instance, &sessionCreateInfo, &state.session));
    SetupOpenXrInputs(state);
    SetupHandTracking(state);

    // P-05: registra a thread principal (unica thread nativa do app — nao ha render thread
    // separada) como critica ao
    // runtime XR, antes de qualquer outra configuracao — best-effort, nao aborta em falha.
    if (state.supportsAndroidThreadSettings) {
        state.pfnSetAndroidApplicationThreadKHR =
            LoadXrFunction<PFN_xrSetAndroidApplicationThreadKHR>(state.instance, "xrSetAndroidApplicationThreadKHR");
        if (state.pfnSetAndroidApplicationThreadKHR != nullptr) {
            uint32_t mainTid = static_cast<uint32_t>(gettid());
            XrResult r1 = state.pfnSetAndroidApplicationThreadKHR(
                state.session, XR_ANDROID_THREAD_TYPE_APPLICATION_MAIN_KHR, mainTid);
            XrResult r2 = state.pfnSetAndroidApplicationThreadKHR(
                state.session, XR_ANDROID_THREAD_TYPE_RENDERER_MAIN_KHR, mainTid);
            if (XR_FAILED(r1) || XR_FAILED(r2)) {
                LOGW("VRPlayerAppVK: xrSetAndroidApplicationThreadKHR (main/render) falhou: %d/%d", r1, r2);
            } else {
                LOGI("VRPlayerAppVK: thread principal (tid=%u) registrada como APPLICATION_MAIN+RENDERER_MAIN", mainTid);
            }
        }
    }

    SetupAdpfSession(state); // F8: mesma thread acima, ja registrada como critica ao runtime XR

    state.pfnRequestDisplayRefreshRateFB =
        LoadXrFunction<PFN_xrRequestDisplayRefreshRateFB>(state.instance, "xrRequestDisplayRefreshRateFB");
    state.pfnEnumerateDisplayRefreshRatesFB =
        LoadXrFunction<PFN_xrEnumerateDisplayRefreshRatesFB>(state.instance, "xrEnumerateDisplayRefreshRatesFB");
    state.pfnGetDisplayRefreshRateFB =
        LoadXrFunction<PFN_xrGetDisplayRefreshRateFB>(state.instance, "xrGetDisplayRefreshRateFB");

    if (state.pfnRequestDisplayRefreshRateFB != nullptr) {
        // P-01: enumera as taxas realmente suportadas pelo runtime em vez de assumir 90Hz —
        // Meta orienta explicitamente a nao assumir e a cair para uma taxa da lista quando o
        // pedido preferido nao tiver sucesso.
        float chosenHz = 90.0f;
        if (state.pfnEnumerateDisplayRefreshRatesFB != nullptr) {
            uint32_t rateCount = 0;
            state.pfnEnumerateDisplayRefreshRatesFB(state.session, 0, &rateCount, nullptr);
            if (rateCount > 0) {
                std::vector<float> rates(rateCount);
                XrResult enumResult = state.pfnEnumerateDisplayRefreshRatesFB(
                    state.session, rateCount, &rateCount, rates.data());
                if (!XR_FAILED(enumResult) && !rates.empty()) {
                    set_supported_refresh_rates(rates.data(), static_cast<uint32_t>(rates.size()));
                    float bestAtOrBelow = -1.0f;
                    float lowestAbove = -1.0f;
                    for (float hz : rates) {
                        if (hz <= 90.0f && hz > bestAtOrBelow) bestAtOrBelow = hz;
                        if (hz > 90.0f && (lowestAbove < 0.0f || hz < lowestAbove)) lowestAbove = hz;
                    }
                    chosenHz = (bestAtOrBelow > 0.0f) ? bestAtOrBelow : lowestAbove;
                    LOGI("VRPlayerAppVK: %u taxas de atualizacao suportadas pelo runtime, escolhida=%.1fHz",
                        rateCount, chosenHz);
                }
            }
        }
        RequestAndConfirmDisplayRefreshRate(state, chosenHz);
    } else {
        LOGI("VRPlayerAppVK: xrRequestDisplayRefreshRateFB not available.");
    }

    CreateReferenceSpace(state);
    // Before CreateSwapchains: CreatePanelSwapchain allocates each panel's per-slot copy command buffers and fences
    // from this pool, and without them every panel copy shares uiCopyCmd with no fence.
    CreateCommandResources(state);
    CreateSwapchains(state);
    // Fase 0.4 T5: estado inicial do modo de foveação, persistido pelo Kotlin e
    // empurrado no startup (VRActivity.onCreate -> nativeSetFoveationMode / nativeSetFoveationEnabled).
    uint32_t startupFovEnabled = get_foveation_enabled();
    uint32_t startupFovMode = get_foveation_mode();
    uint32_t startupLevel = (startupFovEnabled == 0) ? 0 : ((startupFovMode == 4) ? 1 : startupFovMode);
    state.activeFoveationLevel = startupLevel;
    state.activeFoveationVerticalOffset = 0.0f;
    ApplyFoveation(state, startupLevel, 0.0f);
    // Fase 0.3 Seção 2: cria o XrPassthroughFB + layer (pausados). O toggle
    // real acontece no RenderFrame via UpdatePassthrough (polling ~2x/s do
    // estado persistido pelo Kotlin -> nativeSetPassthroughEnabled).
    SetupPassthrough(state);
    UpdatePassthrough(state); // aplica o estado inicial (normalmente OFF)
    SetupPerformanceMetrics(state); // F3: habilita XR_META_performance_metrics (se suportado)
    CreateRenderPass(state);
    CreateFramebuffers(state);
    CreateGraphicsPipeline(state);
    CreateQuadVertexBuffer(state);
    // 3D .cube Color LUT: sampler e textura de identidade inicial
    CreateLutResources(state);
    // Estagio 3: YCbCr + pipeline de video + vertex buffer de video
    VkFormatProperties startupFormatProps{};
    vkGetPhysicalDeviceFormatProperties(state.vkPhysicalDevice, vrplayer::kStartupYcbcrFormat, &startupFormatProps);
    CreateYcbcrAndVideoPipeline(state, vrplayer::StartupYcbcrKey(startupFormatProps.optimalTilingFeatures));
    CreateVideoVertexBuffer(state);
    CreateCurvedVideoVertexBuffer(state);
    // Estagio 4: pipeline de UI/controles (RGBA8888 + AImageReader)
    CreateUiPipeline(state, app);
    InitCursorSwapchain(state);
    InitBeamSwapchain(state);
    // Estagio 5: geometria de esfera, pipeline estereo, beam cursor
    CreateSphereGeometry(state);
    EnsureFisheyeGeometry(state, DEFAULT_FISHEYE_FOV_DEGREES);
    CreateStereoPipeline(state);
    CreateBeamResources(state);
    CreateFeedbackResources(state);
    // Fase 0.3 Seção 8: pipeline de fotos estáticas 360/3D (T8.3, T8.4)
    CreatePhotoPipeline(state);
    // After the video and photo pipelines: the layer conversion pipelines take their descriptor set layouts.
    CreateVideoLayerResources(state);
    // Ambientes Virtuais 3D (Fase 0.3 §1 / Fase 0.5 §3)
    CreateEnvironmentPipeline(state);
    CreateSkyboxPipeline(state);
    CreateParticlesPipeline(state);
    GenerateParticlesMesh(state);
    CreateEnvironmentFadePipeline(state);
    // Modo Ambiente (halo de luz). Depois de
    // CreateUiPipeline de proposito — reusa uiSampler/uiDescriptorSetLayout.
    CreateAmbientTarget(state);
    CreateAmbientPipelines(state);
    // Bind the newly created ambient ping-pong image views into the environment scene descriptor sets.
    UpdateEnvironmentSceneDescriptors(state);

    // O video e iniciado via nativePlayVideo (JNI) quando o usuario seleciona
    // um arquivo no painel de UI — identico ao caminho GLES.
    // Nao ha start_video_playback aqui para nao interferir com o fluxo normal.

    LOGI("Estagios 3-5 (textura video, UI, estereo/esfera, beam) inicializados — loop principal");

    while (app->destroyRequested == 0 && !state.requestExit) {
        PollAndroidEvents(state);
        PollXrEvents(state);

        if (app->destroyRequested != 0 || state.requestExit) break;
        if (!state.sessionRunning) continue;

        // 3D .cube Color LUT: poll de atualizacao antes do frame
        UpdateLut(state);
        // Estagio 3: atualizar frame de video antes de renderizar
        UpdateVideoFrame(state);
        UpdateSecondScreenFrame(state);
        // Estagio 4: atualizar texturas de UI/controles a partir dos AImageReaders
        UpdateUiFrames(state);
        RenderFrame(state);
    }

    LOGI("Encerrando: destruindo sessao/recursos Vulkan");

    // C-02: Aguarda GPU terminar qualquer frame/comando em voo antes de desalocar
    if (state.vkDevice != VK_NULL_HANDLE) {
        VKR(vkDeviceWaitIdle(state.vkDevice));
    }

    // C-03: Destruir ordenadamente todos os 41 recursos Vulkan e 3 AImageReaders
    DestroyAppResources(state);

    // Fase 0.3 Seção 2: destruir passthrough ANTES de xrDestroySession.
    DestroyPassthrough(state);

    // Fase 0.3 Seção 5: destruir hand trackers ANTES de xrDestroySession.
    DestroyHandTracking(state);

    for (auto& eye : state.eyes) {
        if (eye.handle != XR_NULL_HANDLE) xrDestroySwapchain(eye.handle);
    }
    DestroyPanelSwapchain(state, state.uiPanelSwapchain);
    DestroyPanelSwapchain(state, state.controlsPanelSwapchain);
    DestroyPanelSwapchain(state, state.modalPanelSwapchain);
    DestroyPanelSwapchain(state, state.browserPanelSwapchain);
    if (state.cursorSwapchain.handle != XR_NULL_HANDLE) xrDestroySwapchain(state.cursorSwapchain.handle);
    if (state.beamSwapchain.handle != XR_NULL_HANDLE) xrDestroySwapchain(state.beamSwapchain.handle);
    if (state.localSpace != XR_NULL_HANDLE) xrDestroySpace(state.localSpace);
    if (state.session != XR_NULL_HANDLE) xrDestroySession(state.session);
    if (state.vkDevice != VK_NULL_HANDLE) vkDestroyDevice(state.vkDevice, nullptr);
    if (state.vkInstance != VK_NULL_HANDLE) vkDestroyInstance(state.vkInstance, nullptr);
    if (state.instance != XR_NULL_HANDLE) xrDestroyInstance(state.instance);

    // C-04: Limpa o estado global no fechamento para deixar o processo em cache limpo
    reset_process_state();
    ResetGlobalState();

    // C-01: Desanexar thread nativa da JVM antes de retornar de android_main
    if (app && app->activity && app->activity->vm) {
        JNIEnv* env = nullptr;
        if (app->activity->vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_OK) {
            app->activity->vm->DetachCurrentThread();
        }
    }
}
