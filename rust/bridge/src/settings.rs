use crate::{
    cstr_to_string, INITIAL_ORIENTATION_PENDING, INITIAL_ORIENTATION_PITCH,
    INITIAL_ORIENTATION_ROLL, INITIAL_ORIENTATION_YAW, KEYBOARD_ACTIVE, MONO_VIEW, PAUSE_ON_EXIT,
    QUALITY_CONTROLLER, SCREEN_MODE, SCREEN_MODE_COUNT, SCREEN_MODE_OVERRIDE, SWAP_EYES,
};
use std::sync::atomic::{AtomicBool, AtomicU32, Ordering};

#[no_mangle]
pub extern "C" fn set_keyboard_active(active: u32) {
    KEYBOARD_ACTIVE.store(active != 0, Ordering::Relaxed);
}

#[no_mangle]
pub extern "C" fn get_keyboard_active() -> u32 {
    KEYBOARD_ACTIVE.load(Ordering::Relaxed) as u32
}

// Fase 0.4 T5: Foveated Rendering (via extensao OpenXR XR_FB_foveation
// no caminho Vulkan — ver native/src/vr_player_app_vulkan.cpp).
// 0=Off, 1=Low, 2=Medium, 3=High, 4=Auto
static FOVEATION_MODE: AtomicU32 = AtomicU32::new(0);
static FOVEATION_ENABLED: AtomicBool = AtomicBool::new(false);

#[no_mangle]
pub extern "C" fn set_foveation_mode(mode: u32) {
    FOVEATION_MODE.store(mode, Ordering::Relaxed);
    FOVEATION_ENABLED.store(mode != 0, Ordering::Relaxed);
}

#[no_mangle]
pub extern "C" fn get_foveation_mode() -> u32 {
    FOVEATION_MODE.load(Ordering::Relaxed)
}

#[no_mangle]
pub extern "C" fn set_foveation_enabled(enabled: u32) {
    let mode = if enabled != 0 { 4 } else { 0 }; // Default para Auto (4) quando ativado via toggle booleano
    set_foveation_mode(mode);
}

/// Polling de baixa frequencia (~1x/s, nao a cada frame) pelo loop principal
/// do caminho Vulkan — aplicar via xrUpdateSwapchainFB nao e uma operacao de
/// frame, ver comentario em ApplyFoveation.
#[no_mangle]
pub extern "C" fn get_foveation_enabled() -> u32 {
    FOVEATION_ENABLED.load(Ordering::Relaxed) as u32
}

// Fase 0.3 Seção 2: Passthrough / Mixed Reality (XR_FB_passthrough, caminho
// Vulkan — ver native/src/vr_player_app_vulkan.cpp: SetupPassthrough/
// UpdatePassthrough). Mesmo padrao dos demais toggles de render: o bridge so
// guarda o estado desejado (atomic), o render loop C++ faz polling ~1x/s e
// aplica via xrPassthroughLayerResumeFB/PauseFB.
//
// PASSTHROUGH_ENABLED  — preferencia do usuario (botao da UI / FeatureFlags).
// PASSTHROUGH_SUPPORTED — escrito pelo C++ apos checar a extensao na criacao
//   da XrInstance; lido pelo Kotlin via JNI (nativeIsPassthroughSupported)
//   pra decidir se o botao sai de DISABLED. Default false: em GLES nada
//   escreve isso, entao o botao continua desabilitado, que e o correto
//   (passthrough e Vulkan-only aqui).
static PASSTHROUGH_ENABLED: AtomicBool = AtomicBool::new(false);
static PASSTHROUGH_SUPPORTED: AtomicBool = AtomicBool::new(false);
static PASSTHROUGH_OPACITY_BITS: AtomicU32 = AtomicU32::new(0x3F800000); // 1.0f32
static PASSTHROUGH_EDGE_RENDERING: AtomicBool = AtomicBool::new(false);

#[no_mangle]
pub extern "C" fn set_passthrough_enabled(enabled: u32) {
    PASSTHROUGH_ENABLED.store(enabled != 0, Ordering::Relaxed);
}

/// Polling de baixa frequencia (~1x/s) pelo render loop Vulkan — ver
/// UpdatePassthrough.
#[no_mangle]
pub extern "C" fn get_passthrough_enabled() -> u32 {
    PASSTHROUGH_ENABLED.load(Ordering::Relaxed) as u32
}

/// Chamado pelo C++ (Vulkan) na inicializacao, depois de descobrir se
/// XR_FB_passthrough esta disponivel no runtime.
#[no_mangle]
pub extern "C" fn set_passthrough_supported(supported: u32) {
    PASSTHROUGH_SUPPORTED.store(supported != 0, Ordering::Relaxed);
}

/// Lido pelo Kotlin (VRActivity.nativeIsPassthroughSupported) pra habilitar
/// ou nao o botao de passthrough no painel de controles.
#[no_mangle]
pub extern "C" fn get_passthrough_supported() -> u32 {
    PASSTHROUGH_SUPPORTED.load(Ordering::Relaxed) as u32
}

#[no_mangle]
pub extern "C" fn set_passthrough_opacity(opacity: f32) {
    PASSTHROUGH_OPACITY_BITS.store(opacity.clamp(0.0, 1.0).to_bits(), Ordering::Relaxed);
}

#[no_mangle]
pub extern "C" fn get_passthrough_opacity() -> f32 {
    f32::from_bits(PASSTHROUGH_OPACITY_BITS.load(Ordering::Relaxed))
}

#[no_mangle]
pub extern "C" fn set_passthrough_edge_rendering(enabled: u32) {
    PASSTHROUGH_EDGE_RENDERING.store(enabled != 0, Ordering::Relaxed);
}

#[no_mangle]
pub extern "C" fn get_passthrough_edge_rendering() -> u32 {
    PASSTHROUGH_EDGE_RENDERING.load(Ordering::Relaxed) as u32
}

// Suporte a Chroma Key e Packed Alpha (DeoVR/HereSphere) em tempo real para vídeos 3D / 2D com Passthrough
// 0 = Desativado, 1 = Chroma Key (cor YCbCr), 2 = DeoVR/HereSphere 6-Segment Packed Alpha
static CHROMA_KEY_MODE: AtomicU32 = AtomicU32::new(0);
static CHROMA_KEY_COLOR: AtomicU32 = AtomicU32::new(0x00FF00); // Verde padrão (#00FF00)
static CHROMA_KEY_SIMILARITY_BITS: AtomicU32 = AtomicU32::new(0x3EB33333); // 0.35f32
static CHROMA_KEY_SMOOTHNESS_BITS: AtomicU32 = AtomicU32::new(0x3DCCCCCD); // 0.10f32

#[no_mangle]
pub extern "C" fn set_chroma_key_enabled(mode: u32) {
    CHROMA_KEY_MODE.store(mode, Ordering::Relaxed);
}

#[no_mangle]
pub extern "C" fn get_chroma_key_enabled() -> u32 {
    CHROMA_KEY_MODE.load(Ordering::Relaxed)
}

#[no_mangle]
pub extern "C" fn set_chroma_key_mode(mode: u32) {
    CHROMA_KEY_MODE.store(mode, Ordering::Relaxed);
}

#[no_mangle]
pub extern "C" fn get_chroma_key_mode() -> u32 {
    CHROMA_KEY_MODE.load(Ordering::Relaxed)
}

#[no_mangle]
pub extern "C" fn set_chroma_key_color(color: u32) {
    CHROMA_KEY_COLOR.store(color & 0x00FFFFFF, Ordering::Relaxed);
}

#[no_mangle]
pub extern "C" fn get_chroma_key_color() -> u32 {
    CHROMA_KEY_COLOR.load(Ordering::Relaxed)
}

#[no_mangle]
pub extern "C" fn set_chroma_key_similarity(sim: f32) {
    CHROMA_KEY_SIMILARITY_BITS.store(sim.clamp(0.01, 1.0).to_bits(), Ordering::Relaxed);
}

#[no_mangle]
pub extern "C" fn get_chroma_key_similarity() -> f32 {
    f32::from_bits(CHROMA_KEY_SIMILARITY_BITS.load(Ordering::Relaxed))
}

#[no_mangle]
pub extern "C" fn set_chroma_key_smoothness(smooth: f32) {
    CHROMA_KEY_SMOOTHNESS_BITS.store(smooth.clamp(0.001, 0.5).to_bits(), Ordering::Relaxed);
}

#[no_mangle]
pub extern "C" fn get_chroma_key_smoothness() -> f32 {
    f32::from_bits(CHROMA_KEY_SMOOTHNESS_BITS.load(Ordering::Relaxed))
}

#[no_mangle]
pub extern "C" fn set_pause_on_exit(enabled: u32) {
    PAUSE_ON_EXIT.store(enabled != 0, Ordering::Relaxed);
}

#[no_mangle]
pub extern "C" fn get_pause_on_exit() -> u32 {
    PAUSE_ON_EXIT.load(Ordering::Relaxed) as u32
}

/// Modo ambiente: halo de luz atrás da tela derivado da cor do
/// frame (bias lighting). So tem efeito no caminho Vulkan — ver
/// native/src/vr_player_app_vulkan.cpp. Desligado por padrão: nunca validado
/// em headset real ate agora.
static AMBIENT_MODE_ENABLED: AtomicBool = AtomicBool::new(false);

#[no_mangle]
pub extern "C" fn set_ambient_mode_enabled(enabled: u32) {
    AMBIENT_MODE_ENABLED.store(enabled != 0, Ordering::Relaxed);
}

#[no_mangle]
pub extern "C" fn get_ambient_mode_enabled() -> u32 {
    AMBIENT_MODE_ENABLED.load(Ordering::Relaxed) as u32
}

// Fase 0.2 T14: Monitoramento Térmico (RNF-PERF-006).
// Guarda o nível térmico atual enviado pelo Kotlin ThermalMonitor (via JNI/C++).
// 0=NORMAL, 1=LIGHT, 2=MODERATE, 3=SEVERE, 4=CRITICAL, 5=SHUTDOWN.
// C++ Vulkan e GLES fazem polling (~1Hz) para aplicar ações no pipeline de render
// (escala de resolução do viewport, refresh rate 72Hz, foveation boost).
static THERMAL_LEVEL: AtomicU32 = AtomicU32::new(0);

#[no_mangle]
pub extern "C" fn set_thermal_level(level: u32) {
    THERMAL_LEVEL.store(level, Ordering::Relaxed);
    // Nível >= 2 (MODERATE) ativa mitigação no prefetch de rede (T14.1/T14.2 PAUSE_PREFETCH)
    protocols::prefetch::set_thermal_throttle_active(level >= 2);
}

#[no_mangle]
pub extern "C" fn get_thermal_level() -> u32 {
    THERMAL_LEVEL.load(Ordering::Relaxed)
}

/// RAM total do aparelho em bytes, reportada uma vez pelo Kotlin
/// (`ActivityManager.MemoryInfo.totalMem`, ver `VRActivity.onCreate`) —
/// escala o teto do buffer profundo pausado (ver
/// `media_logic::buffer_gate::paused_byte_ceiling_for_device`) pela RAM real
/// do aparelho em vez de um numero fixo cravado pro Quest 3, entao um
/// aparelho futuro com menos ou mais memoria recebe automaticamente um teto
/// proporcional (dentro dos limites min/max do buffer_gate). Chamada uma vez
/// no startup; nao ha problema em nao receber isso antes do primeiro
/// load_at() — o buffer_gate cai no valor fixo pre-existente nesse meio-tempo.
#[no_mangle]
pub extern "C" fn set_device_total_memory_bytes(bytes: u64) {
    core::playback::DEVICE_TOTAL_MEMORY_BYTES.store(bytes, Ordering::Relaxed);
}

/// The device's video decoders, one `mime<TAB>name<TAB>hardware(0|1)` line each in
/// MediaCodecList order, reported once by Kotlin (`VRActivity.onCreate`) so a hardware decoder
/// that refuses to configure or start falls back to the next one. Until it arrives, decoders are
/// created by MIME type.
#[no_mangle]
pub extern "C" fn set_video_decoders(list: *const std::os::raw::c_char) {
    if let Some(list) = unsafe { cstr_to_string(list) } {
        core::decoder::set_video_decoders(&list);
    }
}

// Upscaling de vídeo (Vulkan-only, MQSR, SGSR1):
// 0=OFF, 1=QUALITY, 2=PERFORMANCE, 3=AUTO
static UPSCALING_MODE: AtomicU32 = AtomicU32::new(0);

#[no_mangle]
pub extern "C" fn set_upscaling_mode(mode: u32) {
    UPSCALING_MODE.store(mode, Ordering::Relaxed);
}

#[no_mangle]
pub extern "C" fn get_upscaling_mode() -> u32 {
    UPSCALING_MODE.load(Ordering::Relaxed)
}

/// F0: Avalia parâmetros de upscaling e escala de resolução via lógica pura de media-logic
#[no_mangle]
pub extern "C" fn evaluate_upscaling_ffi(
    mode: u32,
    screen_mode: u32,
    video_width: u32,
    video_height: u32,
    thermal_level: u32,
    out_render_scale: *mut f32,
    out_sharpness: *mut f32,
    out_enable_mqsr: *mut u32,
    out_enable_sgsr: *mut u32,
) {
    let mode_enum = media_logic::upscaling::UpscalingMode::from_u32(mode);
    let params = media_logic::upscaling::evaluate_upscaling(
        mode_enum,
        screen_mode,
        video_width,
        video_height,
        thermal_level,
    );
    unsafe {
        if !out_render_scale.is_null() {
            *out_render_scale = params.render_scale;
        }
        if !out_sharpness.is_null() {
            *out_sharpness = params.sharpness;
        }
        if !out_enable_mqsr.is_null() {
            *out_enable_mqsr = params.enable_mqsr as u32;
        }
        if !out_enable_sgsr.is_null() {
            *out_enable_sgsr = params.enable_shader_sgsr as u32;
        }
    }
}

/// Lets the governor pick a display refresh rate that is a whole multiple of the video's
/// frame rate; 0.0 means unknown.
pub(super) fn set_quality_content_fps(fps: f32) {
    if let Ok(mut qc) = QUALITY_CONTROLLER.lock() {
        qc.set_content_fps(fps);
    }
}

pub(super) fn reset_quality_for_new_video() {
    if let Ok(mut qc) = QUALITY_CONTROLLER.lock() {
        qc.reset_for_new_content();
    }
}

#[no_mangle]
pub extern "C" fn quality_controller_set_enabled(enabled: u32) {
    if let Ok(mut qc) = QUALITY_CONTROLLER.lock() {
        qc.set_enabled(enabled != 0);
    }
}

#[no_mangle]
pub extern "C" fn quality_controller_get_enabled() -> u32 {
    if let Ok(qc) = QUALITY_CONTROLLER.lock() {
        qc.is_enabled() as u32
    } else {
        1
    }
}

#[no_mangle]
pub extern "C" fn quality_controller_set_manual_level(level: u32) {
    if let Ok(mut qc) = QUALITY_CONTROLLER.lock() {
        qc.set_manual_level(media_logic::quality::QualityLevel::from_u32(level));
    }
}

#[no_mangle]
pub extern "C" fn quality_controller_get_level() -> u32 {
    if let Ok(qc) = QUALITY_CONTROLLER.lock() {
        qc.current_level().as_u32()
    } else {
        1 // High
    }
}

#[no_mangle]
pub extern "C" fn quality_controller_get_reason() -> u32 {
    if let Ok(qc) = QUALITY_CONTROLLER.lock() {
        qc.last_reason() as u32
    } else {
        0
    }
}

#[no_mangle]
pub extern "C" fn set_supported_refresh_rates(rates: *const f32, count: u32) {
    if rates.is_null() || count == 0 {
        return;
    }
    let slice = unsafe { std::slice::from_raw_parts(rates, count as usize) };
    if let Ok(mut qc) = QUALITY_CONTROLLER.lock() {
        qc.set_supported_refresh_rates(slice.to_vec());
    }
}

#[no_mangle]
pub extern "C" fn set_match_content_frame_rate(enabled: u32) {
    if let Ok(mut qc) = QUALITY_CONTROLLER.lock() {
        qc.set_match_content_frame_rate(enabled != 0);
    }
}

#[no_mangle]
pub extern "C" fn quality_controller_evaluate_and_resolve(
    thermal_level: u32,
    smoothed_gpu_time_ms: f32,
    frame_time_ms: f32,
    dropped_fps: f32,
    current_target_fps: f32,
    upscaling_mode: u32,
    screen_mode: u32,
    video_width: u32,
    video_height: u32,
    out_render_scale: *mut f32,
    out_sharpness: *mut f32,
    out_enable_mqsr: *mut u32,
    out_enable_sgsr: *mut u32,
    out_foveation_level: *mut u32,
    out_foveation_vertical_offset: *mut f32,
    out_target_fps: *mut f32,
    out_quality_level: *mut u32,
    out_transition_reason: *mut u32,
) {
    let sample = media_logic::quality::QualitySample {
        thermal_level,
        smoothed_gpu_time_ms,
        frame_time_ms,
        dropped_fps,
        target_fps: current_target_fps,
    };

    let base_mode = media_logic::upscaling::UpscalingMode::from_u32(upscaling_mode);

    if let Ok(mut qc) = QUALITY_CONTROLLER.lock() {
        let _action = qc.evaluate(&sample);
        let resolved = qc.resolve_params(
            thermal_level,
            base_mode,
            screen_mode,
            video_width,
            video_height,
        );

        unsafe {
            if !out_render_scale.is_null() {
                *out_render_scale = resolved.render_scale;
            }
            if !out_sharpness.is_null() {
                *out_sharpness = resolved.sharpness;
            }
            if !out_enable_mqsr.is_null() {
                *out_enable_mqsr = resolved.enable_mqsr as u32;
            }
            if !out_enable_sgsr.is_null() {
                *out_enable_sgsr = resolved.enable_shader_sgsr as u32;
            }
            if !out_foveation_level.is_null() {
                *out_foveation_level = resolved.foveation_level;
            }
            if !out_foveation_vertical_offset.is_null() {
                *out_foveation_vertical_offset = resolved.foveation_vertical_offset;
            }
            if !out_target_fps.is_null() {
                *out_target_fps = resolved.target_fps;
            }
            if !out_quality_level.is_null() {
                *out_quality_level = resolved.level.as_u32();
            }
            if !out_transition_reason.is_null() {
                *out_transition_reason = resolved.last_reason as u32;
            }
        }
    }
}

/// T1.4: avanca pro proximo modo do ciclo (chamado pelo botao "🧊" do painel
/// de controles). Retorna o novo modo, pra o Kotlin nao precisar de uma
/// chamada extra so pra ler de volta o que acabou de escrever.
#[no_mangle]
pub extern "C" fn cycle_3d_mode() -> u32 {
    let next = (SCREEN_MODE.load(Ordering::Relaxed) + 1) % SCREEN_MODE_COUNT;
    SCREEN_MODE.store(next, Ordering::Relaxed);
    next
}

/// Polling barato pelo render loop (C++, a cada frame) — ver
/// VRPlayerApp::Update() em vr_player_app.cpp.
#[no_mangle]
pub extern "C" fn get_3d_mode() -> u32 {
    SCREEN_MODE.load(Ordering::Relaxed)
}

#[no_mangle]
pub extern "C" fn set_3d_mode(mode: u32) {
    if mode < SCREEN_MODE_COUNT {
        SCREEN_MODE.store(mode, Ordering::Relaxed);
    }
}

/// Seta um override explicito para o modo 3D do proximo video (ou u32::MAX / valor negativo
/// para "sem override / usar auto-deteccao"). Chamado pelo Kotlin ANTES de disparar o play.
#[no_mangle]
pub extern "C" fn set_screen_mode_override(mode: i32) {
    if mode < 0 || mode >= SCREEN_MODE_COUNT as i32 {
        SCREEN_MODE_OVERRIDE.store(u32::MAX, Ordering::Relaxed);
    } else {
        SCREEN_MODE_OVERRIDE.store(mode as u32, Ordering::Relaxed);
    }
}

/// Aplica o modo 3D apos o carregamento de video: se houver override valido, usa-o;
/// caso contrario, usa o modo detectado pelo controller.
pub(super) fn apply_screen_mode_after_load(controller: &core::playback::PlaybackController) {
    let ovr = SCREEN_MODE_OVERRIDE.load(Ordering::Relaxed);
    let final_mode = if ovr < SCREEN_MODE_COUNT {
        ovr
    } else {
        controller.detected_screen_mode()
    };
    set_3d_mode(final_mode);

    if let Some(pose) = controller.initial_pose() {
        INITIAL_ORIENTATION_YAW.store(pose.yaw.to_bits(), Ordering::Relaxed);
        INITIAL_ORIENTATION_PITCH.store(pose.pitch.to_bits(), Ordering::Relaxed);
        INITIAL_ORIENTATION_ROLL.store(pose.roll.to_bits(), Ordering::Relaxed);
        INITIAL_ORIENTATION_PENDING.store(true, Ordering::Release);
    } else {
        INITIAL_ORIENTATION_YAW.store(0, Ordering::Relaxed);
        INITIAL_ORIENTATION_PITCH.store(0, Ordering::Relaxed);
        INITIAL_ORIENTATION_ROLL.store(0, Ordering::Relaxed);
        INITIAL_ORIENTATION_PENDING.store(true, Ordering::Release);
    }
}

/// T9 (historico): ao carregar um arquivo novo, o modo 3D da reproducao
/// anterior nao deve vazar pro proximo video — chamado pelo `load()` da
/// sessao de playback (ver nota em `start_video_playback`, em playback_control.rs, e
/// `start_smb_playback`, em network.rs). Sempre volta pra 2D; auto-deteccao (quando estiver ligada ao
/// bridge, ver docs/phases/PHASE-0.2-3D-NETWORK.md T3.4 "cache de deteccao")
/// fica para uma sessao futura.
///
/// SWAP_EYES deliberadamente NAO e resetado aqui: reportado que o usuario
/// precisava reativar "swap eyes" a cada video, porque o conteudo dele e
/// consistentemente invertido na mesma direcao — a preferencia agora e
/// "sticky" (global, sobrevive entre videos) em vez de por-arquivo.
#[no_mangle]
pub extern "C" fn reset_3d_mode() {
    SCREEN_MODE.store(0, Ordering::Relaxed);
    INITIAL_ORIENTATION_YAW.store(0, Ordering::Relaxed);
    INITIAL_ORIENTATION_PITCH.store(0, Ordering::Relaxed);
    INITIAL_ORIENTATION_ROLL.store(0, Ordering::Relaxed);
    INITIAL_ORIENTATION_PENDING.store(true, Ordering::Release);
}

/// Consome a orientação inicial da câmera/cena (yaw, pitch, roll em radianos)
/// especificada nos metadados do container de vídeo (ex: MP4 prhd / AVSphericalMapping).
///
/// Retorna 1 se uma nova orientação estiver disponível e preenche os ponteiros não-nulos;
/// retorna 0 se nenhuma orientação inicial pendente existir.
#[no_mangle]
pub extern "C" fn consume_initial_orientation(
    yaw: *mut f32,
    pitch: *mut f32,
    roll: *mut f32,
) -> u32 {
    if INITIAL_ORIENTATION_PENDING.swap(false, Ordering::AcqRel) {
        if !yaw.is_null() {
            let bits = INITIAL_ORIENTATION_YAW.load(Ordering::Relaxed);
            unsafe { *yaw = f32::from_bits(bits) };
        }
        if !pitch.is_null() {
            let bits = INITIAL_ORIENTATION_PITCH.load(Ordering::Relaxed);
            unsafe { *pitch = f32::from_bits(bits) };
        }
        if !roll.is_null() {
            let bits = INITIAL_ORIENTATION_ROLL.load(Ordering::Relaxed);
            unsafe { *roll = f32::from_bits(bits) };
        }
        1
    } else {
        0
    }
}

/// T1.5: "swap eyes" — inverte qual metade do frame SBS/OU vai pro olho
/// esquerdo/direito. Cuidado do doc (secao 1, CAUTION "Olho trocado causa
/// nausea"): fica facil de alcancar (botao dedicado, nao escondido num menu)
/// justamente por isso.
///
/// Retorna `u32` (0/1) em vez de `bool` — nenhuma outra funcao deste bridge
/// cruza a fronteira C ABI com `bool` (ver as outras funcoes acima, todas
/// f32/i32/u32), mantido assim de proposito para nao introduzir um tipo cujo
/// layout C ABI e menos obviamente estavel entre rustc/NDK clang.
#[no_mangle]
pub extern "C" fn toggle_swap_eyes() -> u32 {
    let next = !SWAP_EYES.load(Ordering::Relaxed);
    SWAP_EYES.store(next, Ordering::Relaxed);
    next as u32
}

#[no_mangle]
pub extern "C" fn get_swap_eyes() -> u32 {
    SWAP_EYES.load(Ordering::Relaxed) as u32
}

#[no_mangle]
pub extern "C" fn toggle_mono_view() -> u32 {
    let next = !MONO_VIEW.load(Ordering::Relaxed);
    MONO_VIEW.store(next, Ordering::Relaxed);
    next as u32
}

#[no_mangle]
pub extern "C" fn get_mono_view() -> u32 {
    MONO_VIEW.load(Ordering::Relaxed) as u32
}
