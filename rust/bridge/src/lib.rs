// Bridge Rust -> C++: API C ABI plana (extern "C"), consumida diretamente
// por native/src/vr_player_app.cpp. O Kotlin nunca chama este crate
// diretamente — ele so fala com o C++ via JNI (ver VRActivity.kt), que e
// quem precisa de acesso sincrono e de baixo overhead ao frame decodificado
// a cada frame do render loop OpenXR. Por isso um bridge Kotlin<->Rust via
// UniFFI (cogitado no ADR-002 original) nao se aplica aqui: nao ha nenhum
// caminho de chamada onde o Kotlin fale com o Rust sem passar pelo C++.
// Ver ADR-002 (revisado) em docs/REQUIREMENTS.md.

use core::playback::PlaybackController;
use media_logic::download_pause::{is_network_source, NetworkReaders};
use media_logic::player_handles::{self, PlayerHandles, MAX_PLAYERS, PRIMARY_HANDLE};
use once_cell::sync::Lazy;
use std::os::raw::c_void;
use std::sync::atomic::{AtomicBool, AtomicI64, AtomicU32, AtomicU64, Ordering};
use std::sync::{Arc, Mutex, RwLock};

// Nenhum backend de `log` (facade usada por `protocols`, ex.
// `log::warn!("SftpFileSource: reconectando...")`) era inicializado em
// lugar nenhum do workspace — achado nesta sessao (docs/NETWORK-IO-PERFORMANCE.md):
// sem `log::set_logger`, toda chamada `log::warn!`/`log::info!` e um no-op
// silencioso, entao os logs de diagnostico de rede adicionados nas sessoes
// anteriores nunca apareciam no logcat. Implementacao minima em vez de puxar
// a crate `android_logger` (que nao estava em nenhuma arvore de dependencia
// deste workspace ainda) — so redireciona pra `__android_log_write`, mesmo
// mecanismo que o resto do bridge ja usa.
struct AndroidLogger;

impl log::Log for AndroidLogger {
    fn enabled(&self, _metadata: &log::Metadata) -> bool {
        true
    }

    fn log(&self, record: &log::Record) {
        let prio = match record.level() {
            log::Level::Error => 6, // ANDROID_LOG_ERROR
            log::Level::Warn => 5,  // ANDROID_LOG_WARN
            log::Level::Info => 4,  // ANDROID_LOG_INFO
            log::Level::Debug => 3, // ANDROID_LOG_DEBUG
            log::Level::Trace => 2, // ANDROID_LOG_VERBOSE
        };
        unsafe {
            log(prio, &format!("[{}] {}", record.target(), record.args()));
        }
    }

    fn flush(&self) {}
}

static ANDROID_LOGGER: AndroidLogger = AndroidLogger;

// One controller per player handle (#48): each owns its decoder, demux/video/audio threads and
// frame slot. Slot 0 is the primary player, the only one with audio.
static CONTROLLERS: Lazy<[Arc<Mutex<PlaybackController>>; MAX_PLAYERS]> = Lazy::new(|| {
    // Forcado aqui (nao num JNI_OnLoad — este crate nao tem um) porque
    // CONTROLLER e a primeira coisa que praticamente toda funcao extern "C"
    // deste bridge toca; qualquer thread de sessao (prefetch, demux, decode)
    // so nasce depois de load_at(), que ja exige o mutex de CONTROLLER —
    // ou seja, o logger sempre esta pronto antes de qualquer log::* rodar.
    let _ = log::set_logger(&ANDROID_LOGGER);
    log::set_max_level(log::LevelFilter::Info);
    // Sem isto, panic em thread de fundo morre silencioso: stderr nao vai pro logcat neste app.
    std::panic::set_hook(Box::new(|info| log::error!("PANIC: {info}")));
    core::log::set_error_callback(set_last_playback_error);
    std::array::from_fn(|index| {
        Arc::new(Mutex::new(if index == PRIMARY_HANDLE as usize {
            PlaybackController::new()
        } else {
            PlaybackController::new_secondary()
        }))
    })
});

// Handle 0. Every extern "C" function without a handle parameter acts on it, so the existing
// single-screen call sites keep the exact same code path.
static CONTROLLER: Lazy<Arc<Mutex<PlaybackController>>> =
    Lazy::new(|| CONTROLLERS[PRIMARY_HANDLE as usize].clone());

static PLAYER_HANDLES: Lazy<Mutex<PlayerHandles>> = Lazy::new(|| Mutex::new(PlayerHandles::new()));

// Latest start/stop command per player slot, the primary included. Start/stop run on background
// threads and may take the controller lock out of order; a command that is no longer the latest
// one when it gets the lock does nothing, so a stop or an older start can never tear down or
// replace a source that was started after it.
static PLAYER_COMMAND_SEQ: [AtomicU64; MAX_PLAYERS] = [const { AtomicU64::new(0) }; MAX_PLAYERS];
const PRIMARY_INDEX: usize = PRIMARY_HANDLE as usize;

// Command sequence (PLAYER_COMMAND_SEQ) of the last start that failed to load on a secondary
// slot, 0 for none. No frame will ever arrive for it, so the render thread polls this to close
// the second screen instead of leaving an empty quad open (see UpdateSecondScreenFrame). Any
// later command makes it stale, so a failure can never be reported for a newer source.
static SECONDARY_FAILED_SEQ: [AtomicU64; MAX_PLAYERS] = [const { AtomicU64::new(0) }; MAX_PLAYERS];

// Who wants offline downloads paused (#360). Every change goes through
// update_network_readers, which hands the download worker the OR of all entries.
static NETWORK_READERS: Mutex<NetworkReaders> = Mutex::new(NetworkReaders::new());

fn update_network_readers(change: impl FnOnce(&mut NetworkReaders)) {
    let mut readers = NETWORK_READERS
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner);
    change(&mut readers);
    // Set under the lock so two concurrent changes reach the worker in the order they applied.
    DOWNLOAD_MANAGER.set_playback_active(readers.should_pause_downloads());
}

// Every start/stop takes its command number and sets its network entry in one step under the
// record's lock, so the failed-load check and reset_process_state (another thread) never see one
// without the other. Called before any load thread is spawned, so the last command holds even
// when the loads finish out of order.
fn begin_player_command(handle: u32, network: bool) -> u64 {
    let Some(index) = player_handles::slot_index(handle) else {
        return 0;
    };
    let mut seq = 0;
    update_network_readers(|readers| {
        seq = next_player_command(index);
        readers.set_player(handle, network);
    });
    seq
}

// A failed load leaves nothing reading from the network, unless a newer command already took
// the slot over and set the entry itself.
fn clear_network_source_after_failed_load(handle: u32, seq: u64) {
    let Some(index) = player_handles::slot_index(handle) else {
        return;
    };
    update_network_readers(|readers| {
        if is_latest_player_command(index, seq) {
            readers.set_player(handle, false);
        }
    });
}

/// Controller of a secondary (non-primary) handle, or `None` for handle 0 and out-of-range
/// handles. Callers route handle 0 to the original handle-less functions instead.
fn secondary_controller(handle: u32) -> Option<(usize, &'static Mutex<PlaybackController>)> {
    if handle == PRIMARY_HANDLE {
        return None;
    }
    let index = player_handles::slot_index(handle)?;
    Some((index, &CONTROLLERS[index]))
}

// Anel circular de erros de reprodução (N6). Mantém histórico e preserva polling para Toast.
static ERROR_RING: Lazy<media_logic::error_ring::ErrorRingBuffer> = Lazy::new(|| {
    media_logic::error_ring::ErrorRingBuffer::new(
        media_logic::error_ring::ErrorRingBuffer::DEFAULT_CAPACITY,
    )
});

// Gerenciador de downloads offline (Fase 0.4 Seção 4).
static DOWNLOAD_MANAGER: Lazy<Arc<protocols::download::DownloadManager>> =
    Lazy::new(|| Arc::new(protocols::download::DownloadManager::new(2)));

// Contador (nao bool) porque duas chamadas de carregamento podem se
// sobrepor (ex.: usuario solta o seek e arrasta de novo antes da primeira
// terminar) — com um bool simples, a primeira terminando derrubaria a flag
// enquanto a segunda ainda esta em andamento. So incrementado/decrementado
// por `spawn_loading`, nunca lido dentro do lock de CONTROLLER (para nao
// arriscar contencao/deadlock com ele).
static LOADING_COUNT: AtomicU32 = AtomicU32::new(0);

/// Roda `f` numa thread separada com o contador de loading incrementado
/// durante a execucao — usado em todo ponto que faz stop()+load()/seek()
/// (reconexao de rede + reprobe do demuxer podem levar segundos, ver
/// docs/NETWORK-IO-PERFORMANCE.md). UI consome via get_playback_is_loading()
/// (polling, mesmo padrao de get_video_progress) para mostrar um indicador
/// de carregamento em vez de a tela simplesmente parar de responder.
fn spawn_loading<F: FnOnce() + Send + 'static>(f: F) {
    LOADING_COUNT.fetch_add(1, Ordering::Relaxed);
    std::thread::spawn(move || {
        f();
        LOADING_COUNT.fetch_sub(1, Ordering::Relaxed);
    });
}

/// Debug/UI (docs/DEBUGGING.md): 1 enquanto ha pelo menos um load()/seek()
/// em andamento em background (ver spawn_loading acima), 0 caso contrario.
/// Nao toca o mutex de CONTROLLER — pode ser chamado a qualquer momento,
/// inclusive enquanto load()/seek() o segura, sem risco de bloquear.
#[no_mangle]
pub extern "C" fn get_playback_is_loading() -> u32 {
    (LOADING_COUNT.load(Ordering::Relaxed) > 0) as u32
}

/// UI (feedback de play/pause): estado real da sessao, nao um espelho
/// otimista do que o Kotlin acha que mandou — reage a qualquer caminho que
/// mude o play/pause (botao na tela, botao do controle VR, auto-pause por
/// perda de foco). try_lock (mesmo motivo de get_video_progress): chamada
/// periodica ~10Hz, nunca deve bloquear o render loop. Em contencao
/// (load()/seek() em andamento — get_playback_is_loading() ja sinaliza
/// isso), devolve 0: nao ha sessao tocando ainda de qualquer forma nesse
/// momento.
#[no_mangle]
pub extern "C" fn get_playback_is_playing() -> u32 {
    match CONTROLLER.try_lock() {
        Ok(controller) => controller.is_playing() as u32,
        Err(_) => 0,
    }
}

// Nao chamada mais pelas funcoes de tira de scrub (ver comentario "Experimento"
// em smb_generate_thumbnail_strip/sftp_generate_thumbnail_strip) — mantida e
// nao removida de proposito, pra poder reverter rapido esse experimento se o
// crash de driver documentado voltar a acontecer em hardware real.
// try_lock (nao lock() — chamador nao deve travar); em contencao assume ativo (mais seguro).
#[allow(dead_code)]
fn playback_is_active() -> bool {
    match CONTROLLER.try_lock() {
        Ok(controller) => controller.is_playing(),
        Err(_) => true,
    }
}

// Feedback visual de acao desenhado pelo C++ sobre a tela de video (o flash do
// painel Kotlin so aparece com o painel visivel). Um AtomicU64 so: sequencia
// nos 32 bits altos, tipo nos baixos — snapshot atomico numa leitura.
// Tipo (DEVE casar com `enum class FeedbackKind` em native/src/vr_player_feedback_overlay.h):
//   0=nenhum, 1=play, 2=pause, 3=seek adiante, 4=seek atras
static FEEDBACK_EVENT: AtomicU64 = AtomicU64::new(0);
const FEEDBACK_PLAY: u32 = 1;
const FEEDBACK_PAUSE: u32 = 2;
const FEEDBACK_SEEK_FORWARD: u32 = 3;
const FEEDBACK_SEEK_BACKWARD: u32 = 4;

fn emit_playback_feedback(kind: u32) {
    let _ = FEEDBACK_EVENT.fetch_update(Ordering::Relaxed, Ordering::Relaxed, |prev| {
        Some((((prev >> 32) + 1) << 32) | u64::from(kind))
    });
}

/// UI: ultimo evento de feedback. A sequencia (32 bits altos) muda a cada
/// disparo, e so o que o C++ precisa pra reiniciar a animacao — nao ha
/// relogio compartilhado entre Rust e o render loop. Nunca bloqueia.
#[no_mangle]
pub extern "C" fn get_playback_feedback_event() -> u64 {
    FEEDBACK_EVENT.load(Ordering::Relaxed)
}

// P-05: tid das 3 threads do pipeline de
// reproducao (rust/core/src/playback.rs), pra C++ registrar como thread critica ao runtime XR
// via xrSetAndroidApplicationThreadKHR — so C++ tem o XrSession, entao o registro em si
// acontece la; aqui so expomos os tids publicados pelas proprias threads (mesmo idioma de
// polling de estatica atomica usado por get_playback_feedback_event/get_video_progress acima).
// 0 = a thread ainda nao subiu nesta sessao de reproducao.
#[no_mangle]
pub extern "C" fn get_demux_thread_tid() -> i32 {
    core::playback::DEMUX_THREAD_TID.load(Ordering::Relaxed)
}

#[no_mangle]
pub extern "C" fn get_video_thread_tid() -> i32 {
    core::playback::VIDEO_THREAD_TID.load(Ordering::Relaxed)
}

#[no_mangle]
pub extern "C" fn get_audio_thread_tid() -> i32 {
    core::playback::AUDIO_THREAD_TID.load(Ordering::Relaxed)
}

// T1.4/T1.5/T2: modo de exibicao 3D (2D/SBS/OU/360/180) e swap-eyes. Isto e
// puro ESTADO DE APRESENTACAO — nao afeta o Demuxer/PlaybackController (o
// video decodificado e sempre o mesmo frame RGBA; o que muda e SO como
// vr_player_app.cpp escolhe geometria/shader/UV pra desenhar aquele frame).
// Por isso fica aqui como atomics simples em vez de dentro de
// PlaybackController: nao ha necessidade de serializar acesso com o resto do
// estado de playback, e VRPlayerApp::Update() (C++) faz polling barato disto
// a cada frame, exatamente como ja faz com get_video_volume/get_playback_speed.
//
// Codificacao numerica (DEVE casar exatamente com `enum class ScreenMode` em
// native/include/screen_mode.h, com `rust/media-logic/src/format3d.rs` e com
// `ScreenFormatCatalog.kt` em Kotlin):
//   0=2D, 1=SBS, 2=SBS half, 3=OU, 4=OU half,
//   5=360 mono, 6=180 mono, 7=360 SBS, 8=360 OU, 9=180 SBS,
//   10=Cubemap 3x2 mono, 11=Cubemap 6x1 mono, 12=EAC 3x2 mono,
//   13=Cubemap 3x2 SBS, 14=EAC 3x2 SBS, 15=Fisheye 190 mono, 16=Fisheye 190 SBS
// T2.4/T2.5 (estereo 360/180): a pesquisa sobre como este pipeline OVRFW
// sinaliza "qual olho" pro shader (ver vr_player_app.cpp) achou a resposta —
// o framework ja seta um uniform `ViewID`/`VIEW_ID` (0/1) em toda chamada de
// desenho quando multiview esta desligado (esta neste app), sem precisar de
// GL_OVR_multiview2 nem de um contador manual do lado app. Com isso, a
// separacao real de olho para SBS/OU (flat E esferico) esta implementada —
// ver os shaders em vr_player_app.cpp::SessionInit(). Vr180 OU nao foi
// adicionado ao ciclo (nenhum exemplo real encontrado desse empacotamento;
// trivial de acrescentar depois, o shader ja suporta via uStereoLayout=2 +
// uPolar180=1 juntos).
static SCREEN_MODE: AtomicU32 = AtomicU32::new(0);
const SCREEN_MODE_COUNT: u32 = 17;
static SWAP_EYES: AtomicBool = AtomicBool::new(false);
static MONO_VIEW: AtomicBool = AtomicBool::new(false);
static INITIAL_ORIENTATION_PENDING: AtomicBool = AtomicBool::new(false);
static INITIAL_ORIENTATION_YAW: AtomicU32 = AtomicU32::new(0);
static INITIAL_ORIENTATION_PITCH: AtomicU32 = AtomicU32::new(0);
static INITIAL_ORIENTATION_ROLL: AtomicU32 = AtomicU32::new(0);

// Bug reportado em validacao real de headset: o painel "Adicionar servidor"
// (e qualquer outro com EditText) ficava transparente durante a digitacao,
// porque o teclado nativo do Meta Quest (VRActivity.showNativeKeyboardFor)
// e um overlay do SISTEMA, fora do controle deste app — o raio do
// controller aponta pro teclado, nao mais pro quad do painel, entao o
// auto-hide por inatividade (`m_uiIdleTime`, vr_player_app.cpp) contava
// isso como "usuario nao esta olhando pro painel" e comecava o fade out
// depois de kUiAutoHideSeconds, mesmo com o usuario digitando ativamente.
// `KEYBOARD_ACTIVE` e setado pelo Kotlin exatamente no mesmo momento em que
// o teclado nativo abre/fecha (ver VRActivity.showNativeKeyboardFor/
// hideNativeKeyboard) e checado pelo render loop C++ a cada frame pra
// suprimir o auto-hide enquanto for true.
static KEYBOARD_ACTIVE: AtomicBool = AtomicBool::new(false);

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

/// Preferência do usuário para pausar automaticamente ao sair pro menu do sistema / passthrough.
/// Ativada por padrão (true).
static PAUSE_ON_EXIT: AtomicBool = AtomicBool::new(true);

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

// Fase 0.4 F1/F2: Instância global do QualityController
static QUALITY_CONTROLLER: Lazy<Mutex<media_logic::quality::QualityController>> =
    Lazy::new(|| Mutex::new(media_logic::quality::QualityController::new()));

/// Lets the governor pick a display refresh rate that is a whole multiple of the video's
/// frame rate; 0.0 means unknown.
fn set_quality_content_fps(fps: f32) {
    if let Ok(mut qc) = QUALITY_CONTROLLER.lock() {
        qc.set_content_fps(fps);
    }
}

fn reset_quality_for_new_video() {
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

static SCREEN_MODE_OVERRIDE: AtomicU32 = AtomicU32::new(u32::MAX);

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
fn apply_screen_mode_after_load(controller: &core::playback::PlaybackController) {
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
/// sessao de playback (ver nota em `start_video_playback`/`start_smb_playback`
/// abaixo). Sempre volta pra 2D; auto-deteccao (quando estiver ligada ao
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

#[no_mangle]
pub extern "C" fn get_current_video_frame() -> *mut c_void {
    // try_lock (nao lock!): chamada incondicional a cada frame pelo render
    // loop (C++, GLES e Vulkan). `load()`/`load_at()` (playback.rs) segura
    // este mesmo mutex durante TODO o carregamento — abrir a
    // conexao/arquivo, sondar o demuxer, configurar o MediaCodec — o que
    // pode levar segundos de verdade em rede (SFTP/SMB) ou arquivos
    // grandes. Com `lock()` bloqueante aqui, o render loop inteiro
    // (renderizacao E processamento de input, tudo na mesma thread)
    // travava ate o load() terminar — bug reportado em teste real de
    // hardware ("trava a interface toda ao dar play", pior em SFTP e em
    // arquivos maiores, exatamente o padrao de demora do load()). Se o
    // lock estiver ocupado, so devolve null — o render loop ja trata isso
    // como "sem frame ainda" (cai no quad solido de fallback), sem travar.
    match CONTROLLER.try_lock() {
        Ok(controller) => controller.get_current_frame(),
        Err(_) => std::ptr::null_mut(),
    }
}

/// `get_current_video_frame` plus the frame's visible area, written to `crop` packed as
/// `left << 48 | top << 32 | right << 16 | bottom` (right/bottom exclusive, see
/// media_logic::crop::pack_crop). `0` means "sample the whole buffer". `crop` is left as is when
/// no frame is returned.
#[no_mangle]
pub extern "C" fn get_current_video_frame_with_crop(crop: *mut u64) -> *mut c_void {
    // try_lock for the same reason as get_current_video_frame.
    let Ok(controller) = CONTROLLER.try_lock() else {
        return std::ptr::null_mut();
    };
    let (frame, packed) = controller.get_current_frame_with_crop();
    if !frame.is_null() && !crop.is_null() {
        unsafe {
            *crop = packed;
        }
    }
    frame
}

// Cache do ultimo valor lido de cada contador de instrumentacao — usado
// quando CONTROLLER.try_lock() falha por contencao (load()/seek() em
// andamento). Achado desta sessao (docs/NETWORK-IO-PERFORMANCE.md): as
// versoes anteriores destas funcoes devolviam 0 nesse caso, e o C++ calcula
// um DELTA em uint64_t contra a ultima amostra — 0 produzia um delta negativo
// que "dava a volta" (wraparound unsigned) e um pico de decFps absurdo na
// amostra seguinte. Devolver o ultimo valor conhecido faz o delta dessa
// amostra ser 0 (sem progresso observado), o que e a resposta correta —
// "nao sei" nao e "zero frames".
static LAST_FRAMES_DECODED: AtomicU64 = AtomicU64::new(0);
static LAST_FRAMES_OUTPUT: AtomicU64 = AtomicU64::new(0);
static LAST_FRAMES_DROPPED: AtomicU64 = AtomicU64::new(0);
static LAST_NETWORK_BYTES: AtomicU64 = AtomicU64::new(0);
static LAST_VIDEO_QUEUE_DEPTH: AtomicU32 = AtomicU32::new(0);
// (1 << 32) | 1: square pixels until a video reports its SAR.
static LAST_VIDEO_SAR: AtomicU64 = AtomicU64::new((1 << 32) | 1);
static LAST_VIDEO_HDR: AtomicU32 = AtomicU32::new(0);
// Last HDR transfer code sampled per secondary slot, so a contended lock keeps the tone
// mapping steady instead of falling back to SDR for a frame (as LAST_VIDEO_HDR does).
static LAST_SECONDARY_HDR: [AtomicU32; MAX_PLAYERS] = [const { AtomicU32::new(0) }; MAX_PLAYERS];
static LAST_VIDEO_PRESENTATION_PENDING: AtomicU32 = AtomicU32::new(0);
static LAST_NETWORK_LAST_BLOCK_FETCH_MS: media_logic::session::AtomicF32 =
    media_logic::session::AtomicF32::new(0.0);
static LAST_NETWORK_LAST_BLOCK_MIBS: media_logic::session::AtomicF32 =
    media_logic::session::AtomicF32::new(0.0);
static LAST_NETWORK_BLOCKS_FETCHED: AtomicU64 = AtomicU64::new(0);
static LAST_NETWORK_BLOCKS_DISCARDED: AtomicU64 = AtomicU64::new(0);
static LAST_NETWORK_FETCH_FAILURES: AtomicU64 = AtomicU64::new(0);
static LAST_AUDIO_QUEUE_DEPTH: AtomicU32 = AtomicU32::new(0);
static LAST_DECODE_ERROR_COUNT: AtomicU64 = AtomicU64::new(0);
static LAST_DEMUX_CORRUPT_PACKET_COUNT: AtomicU64 = AtomicU64::new(0);
static LAST_AUDIO_UNDERRUN_COUNT: AtomicU64 = AtomicU64::new(0);
static LAST_SEEK_LATENCY_MS: AtomicU32 = AtomicU32::new(0);
static LAST_AV_DRIFT_MS: media_logic::session::AtomicF32 =
    media_logic::session::AtomicF32::new(0.0);

/// Debug (docs/DEBUGGING.md): total de frames REALMENTE decodificados pela
/// thread de decode, independente de quantas vezes o C++ chama
/// get_current_video_frame() acima pra observar isso. O C++ amostra este
/// contador ao longo do tempo e calcula um delta (frames/segundo real do
/// decode) pra comparar contra o vidFps que ele mesmo calcula por polling —
/// se os dois nao baterem, o gargalo esta no lado do consumo (import/cache
/// Vulkan, taxa de polling do render loop), nao no decode em si. try_lock
/// pelo mesmo motivo de get_current_video_frame() acima (chamada automatica
/// e periodica, nunca deve bloquear o render loop); em contencao devolve o
/// ultimo valor conhecido (ver LAST_FRAMES_DECODED acima), nao 0.
#[no_mangle]
pub extern "C" fn get_video_frames_decoded_count() -> u64 {
    media_logic::session::try_sample_cached(&CONTROLLER, &LAST_FRAMES_DECODED, |controller| {
        controller.get_frames_decoded_count()
    })
}

/// Debug (docs/DEBUGGING.md): total de buffers de saida que o MediaCodec
/// REALMENTE desenfileirou, independente do callback de sync decidir
/// renderizar ou descartar por atraso — ver PlaybackController::get_frames_output_count.
/// Diferente de get_video_frames_decoded_count() (que so conta frames
/// RENDERIZADOS): a investigacao desta sessao achou que os dois numeros
/// batendo nao prova que o decode esta saudavel, porque decoded_count ja e
/// filtrado pelo mesmo descarte por atraso — este contador nao e.
#[no_mangle]
pub extern "C" fn get_video_frames_output_count() -> u64 {
    media_logic::session::try_sample_cached(&CONTROLLER, &LAST_FRAMES_OUTPUT, |controller| {
        controller.get_frames_output_count()
    })
}

/// Debug (docs/DEBUGGING.md): frames produced by MediaCodec that were
/// dropped at presentation time due to arriving late (late_skip_sec threshold).
#[no_mangle]
pub extern "C" fn get_video_frames_dropped_count() -> u64 {
    media_logic::session::try_sample_cached(&CONTROLLER, &LAST_FRAMES_DROPPED, |controller| {
        controller.get_frames_dropped_count()
    })
}

/// Debug (docs/DEBUGGING.md): quantos pacotes de video estao bufferizados
/// entre a thread de demux e a de decode agora. Usa try_sample_cached para
/// reter o ultimo valor durante contencao (ex.: load/seek).
#[no_mangle]
pub extern "C" fn get_video_queue_depth() -> u32 {
    media_logic::session::try_sample_cached(&CONTROLLER, &LAST_VIDEO_QUEUE_DEPTH, |controller| {
        controller.get_video_queue_depth()
    })
}

/// Debug (docs/DEBUGGING.md): frames que o MediaCodec ja decodificou mas a
/// video_thread ainda nao liberou/mostrou — ver PlaybackController::get_video_presentation_pending.
/// Usa try_sample_cached para reter o ultimo valor durante contencao.
#[no_mangle]
pub extern "C" fn get_video_presentation_pending() -> u32 {
    media_logic::session::try_sample_cached(
        &CONTROLLER,
        &LAST_VIDEO_PRESENTATION_PENDING,
        |controller| controller.get_video_presentation_pending(),
    )
}

/// Sample aspect ratio of the current video packed as `numerator << 32 | denominator`
/// (see media_logic::sar::pack_sar). Square pixels (1:1) when unknown. Retains the last
/// value under lock contention (try_sample_cached) so the render loop never sees a bogus SAR.
#[no_mangle]
pub extern "C" fn get_video_sample_aspect_ratio() -> u64 {
    media_logic::session::try_sample_cached(&CONTROLLER, &LAST_VIDEO_SAR, |controller| {
        let (num, den) = controller.video_sar();
        media_logic::sar::pack_sar(num, den)
    })
}

/// T-HDR: 0 = SDR (inclui antes do primeiro load), 1 = PQ, 2 = HLG (ver
/// media_logic::color::TransferFunction::shader_code). Qualquer valor != 0 e
/// HDR. O C++ repassa o codigo ao shader pra escolher o tonemap certo.
#[no_mangle]
pub extern "C" fn get_video_is_hdr() -> u32 {
    media_logic::session::try_sample_cached(&CONTROLLER, &LAST_VIDEO_HDR, |controller| {
        controller.hdr_transfer().shader_code()
    })
}

/// Debug (docs/DEBUGGING.md): bytes recebidos da rede pelo PrefetchReader da
/// fonte atual, soma cumulativa (0 para arquivo local/`http://` puro). O C++
/// amostra isto ao longo do tempo e calcula MiB/s, mesmo padrao de decFps.
#[no_mangle]
pub extern "C" fn get_network_bytes_read() -> u64 {
    media_logic::session::try_sample_cached(&CONTROLLER, &LAST_NETWORK_BYTES, |controller| {
        controller.get_network_bytes_read()
    })
}

/// Debug (docs/DEBUGGING.md): duracao do ULTIMO fetch de bloco completo do
/// PrefetchReader, em ms — diferencia throughput estavel de media baixa por
/// stalls pontuais. Usa try_sample_cached para reter o ultimo valor sob contencao.
#[no_mangle]
pub extern "C" fn get_network_last_block_fetch_ms() -> f32 {
    media_logic::session::try_sample_cached(
        &CONTROLLER,
        &LAST_NETWORK_LAST_BLOCK_FETCH_MS,
        |controller| controller.get_network_last_block_fetch_ms(),
    )
}

/// Debug (docs/DEBUGGING.md): link throughput of the last block fetched by the
/// PrefetchReader, in MiB/s. Usa try_sample_cached para reter o ultimo valor sob contencao.
#[no_mangle]
pub extern "C" fn get_network_last_block_mibs() -> f32 {
    media_logic::session::try_sample_cached(
        &CONTROLLER,
        &LAST_NETWORK_LAST_BLOCK_MIBS,
        |controller| controller.get_network_last_block_mibs(),
    )
}

/// Debug (docs/DEBUGGING.md): blocos buscados pelo PrefetchReader.
/// Usa try_sample_cached para reter o valor cumulativo sob contencao,
/// evitando queda para 0 e falsos resets no sinal de frescor (FreshnessTracker).
#[no_mangle]
pub extern "C" fn get_network_blocks_fetched() -> u64 {
    media_logic::session::try_sample_cached(
        &CONTROLLER,
        &LAST_NETWORK_BLOCKS_FETCHED,
        |controller| controller.get_network_blocks_fetched(),
    )
}

/// Debug (docs/DEBUGGING.md): blocos buscados e descartados por seek do
/// PrefetchReader — ver PlaybackController::get_network_blocks_discarded.
#[no_mangle]
pub extern "C" fn get_network_blocks_discarded() -> u64 {
    media_logic::session::try_sample_cached(
        &CONTROLLER,
        &LAST_NETWORK_BLOCKS_DISCARDED,
        |controller| controller.get_network_blocks_discarded(),
    )
}

/// F4: falhas de fetch de rede — mantem valor sob contencao.
#[no_mangle]
pub extern "C" fn get_network_fetch_failures() -> u64 {
    media_logic::session::try_sample_cached(
        &CONTROLLER,
        &LAST_NETWORK_FETCH_FAILURES,
        |controller| controller.get_network_fetch_failures(),
    )
}

/// F4: blocos especulativos consecutivos desde o ultimo seek nao-sequencial.
#[no_mangle]
pub extern "C" fn get_network_sequential_streak() -> u32 {
    match CONTROLLER.try_lock() {
        Ok(controller) => controller.get_network_sequential_streak(),
        Err(_) => 0,
    }
}

/// F4: 1 se o read-ahead especulativo esta suspenso por throttle termico, 0 caso contrario.
#[no_mangle]
pub extern "C" fn get_network_throttled() -> u32 {
    match CONTROLLER.try_lock() {
        Ok(controller) => controller.get_network_throttled(),
        Err(_) => 0,
    }
}

/// F4: profundidade da fila de audio entre demux e decode — espelho de
/// get_video_queue_depth() acima.
#[no_mangle]
pub extern "C" fn get_audio_queue_depth() -> u32 {
    media_logic::session::try_sample_cached(&CONTROLLER, &LAST_AUDIO_QUEUE_DEPTH, |controller| {
        controller.get_audio_queue_depth()
    })
}

/// "Buffer estilo YouTube": segundos de video ja bufferizados a frente do
/// ponteiro de reproducao (ver PlaybackController::get_buffered_ahead_sec e
/// media_logic::buffer_gate) — alimenta o indicador visual de buffer
/// (secondaryProgress do SeekBar, ver VRControlsPresentation.kt). Sem
/// cache-on-contencao: um valor levemente atrasado nao produz artefato
/// (nao e usado em calculo de delta), mesmo padrao dos getters de rede acima.
#[no_mangle]
pub extern "C" fn get_buffered_ahead_sec() -> f32 {
    match CONTROLLER.try_lock() {
        Ok(controller) => controller.get_buffered_ahead_sec(),
        Err(_) => 0.0,
    }
}

/// F4: contador de erros de decode de video (ver HwDecoder::decode_packet), por sessao.
#[no_mangle]
pub extern "C" fn get_decode_error_count() -> u64 {
    media_logic::session::try_sample_cached(&CONTROLLER, &LAST_DECODE_ERROR_COUNT, |controller| {
        controller.get_decode_error_count()
    })
}

/// F4: contador de pacotes corrompidos descartados pelo demuxer, por sessao.
#[no_mangle]
pub extern "C" fn get_demux_corrupt_packet_count() -> u64 {
    media_logic::session::try_sample_cached(
        &CONTROLLER,
        &LAST_DEMUX_CORRUPT_PACKET_COUNT,
        |controller| controller.get_demux_corrupt_packet_count(),
    )
}

/// F4: contador cumulativo de underruns de audio (canal vazio quando o Oboe pediu amostras).
#[no_mangle]
pub extern "C" fn get_audio_underrun_count() -> u64 {
    media_logic::session::try_sample_cached(&CONTROLLER, &LAST_AUDIO_UNDERRUN_COUNT, |controller| {
        controller.get_audio_underrun_count()
    })
}

/// F4: fases do load_at() — antes so no logcat, agora consultaveis. 0 antes do primeiro load.
#[no_mangle]
pub extern "C" fn get_load_phase_demux_open_ms() -> u32 {
    match CONTROLLER.try_lock() {
        Ok(controller) => controller.get_load_phase_demux_open_ms(),
        Err(_) => 0,
    }
}

#[no_mangle]
pub extern "C" fn get_load_phase_decoder_ready_ms() -> u32 {
    match CONTROLLER.try_lock() {
        Ok(controller) => controller.get_load_phase_decoder_ready_ms(),
        Err(_) => 0,
    }
}

#[no_mangle]
pub extern "C" fn get_load_phase_audio_ready_ms() -> u32 {
    match CONTROLLER.try_lock() {
        Ok(controller) => controller.get_load_phase_audio_ready_ms(),
        Err(_) => 0,
    }
}

// Debug (docs/DEBUGGING.md): duracao do ultimo seek concluido, em ms.
#[no_mangle]
pub extern "C" fn get_last_seek_latency_ms() -> u32 {
    media_logic::session::try_sample_cached(&CONTROLLER, &LAST_SEEK_LATENCY_MS, |controller| {
        controller.get_last_seek_latency_ms()
    })
}

/// Debug (docs/DEBUGGING.md): smoothed A/V drift (master_clock - video_pts), an EMA with
/// α = 0.1 over released video frames, in ms.
#[no_mangle]
pub extern "C" fn get_last_av_drift_ms() -> f32 {
    media_logic::session::try_sample_cached(&CONTROLLER, &LAST_AV_DRIFT_MS, |controller| {
        controller.get_last_av_drift_ms()
    })
}

/// Play on a session stopped by a fatal video decoder error (#179) reloads the file, which joins
/// threads and opens the source, so it runs in the background like `seek_video_playback`.
fn reload_stopped_playback() {
    spawn_loading(|| {
        if let Ok(mut controller) = CONTROLLER.lock() {
            if !controller.needs_reload() {
                return;
            }
            match controller.reload_stopped() {
                Ok(()) => emit_playback_feedback(FEEDBACK_PLAY),
                Err(e) => set_last_playback_error(e),
            }
        }
    });
}

#[no_mangle]
pub extern "C" fn toggle_play_pause() {
    if let Ok(mut controller) = CONTROLLER.try_lock() {
        if controller.needs_reload() {
            drop(controller);
            reload_stopped_playback();
            return;
        }
        controller.toggle_play_pause();
        emit_playback_feedback(if controller.is_playing() {
            FEEDBACK_PLAY
        } else {
            FEEDBACK_PAUSE
        });
    } else {
        std::thread::spawn(|| {
            if let Ok(mut controller) = CONTROLLER.lock() {
                if controller.needs_reload() {
                    drop(controller);
                    reload_stopped_playback();
                    return;
                }
                controller.toggle_play_pause();
                emit_playback_feedback(if controller.is_playing() {
                    FEEDBACK_PLAY
                } else {
                    FEEDBACK_PAUSE
                });
            }
        });
    }
}

#[no_mangle]
pub extern "C" fn on_app_focus_lost() {
    if !PAUSE_ON_EXIT.load(Ordering::Relaxed) {
        return;
    }
    if let Ok(mut controller) = CONTROLLER.try_lock() {
        controller.on_focus_lost();
    } else {
        std::thread::spawn(|| {
            if let Ok(mut controller) = CONTROLLER.lock() {
                controller.on_focus_lost();
            }
        });
    }
    for_each_secondary_controller(PlaybackController::on_focus_lost);
}

#[no_mangle]
pub extern "C" fn on_app_focus_gained() {
    if let Ok(mut controller) = CONTROLLER.try_lock() {
        controller.on_focus_gained();
    } else {
        std::thread::spawn(|| {
            if let Ok(mut controller) = CONTROLLER.lock() {
                controller.on_focus_gained();
            }
        });
    }
    for_each_secondary_controller(PlaybackController::on_focus_gained);
}

/// Applies `f` to every secondary controller, off the caller's thread when one is busy (same
/// try_lock-then-spawn pattern as the primary above).
fn for_each_secondary_controller(f: fn(&mut PlaybackController)) {
    for controller in CONTROLLERS.iter().skip(PRIMARY_HANDLE as usize + 1) {
        if let Ok(mut guard) = controller.try_lock() {
            f(&mut guard);
        } else {
            let controller = controller.clone();
            std::thread::spawn(move || {
                if let Ok(mut guard) = controller.lock() {
                    f(&mut guard);
                }
            });
        }
    }
}

#[no_mangle]
pub extern "C" fn set_session_id(session_id: *const std::os::raw::c_char) {
    let s = unsafe { cstr_to_string(session_id) };
    core::log::set_session_id(s);
}

unsafe fn log(level: i32, msg: &str) {
    core::log::log_android(level, msg);
}

/// Le uma `*const c_char` vinda do JNI. `None` so em ponteiro nulo ou UTF-8
/// invalido — string vazia (`""`, usada para "sem usuario/senha" = guest no
/// SMB) e um `Some("")` valido, nao `None`.
unsafe fn cstr_to_string(ptr: *const std::os::raw::c_char) -> Option<String> {
    if ptr.is_null() {
        return None;
    }
    unsafe { std::ffi::CStr::from_ptr(ptr) }
        .to_str()
        .ok()
        .map(|s| s.to_string())
}

/// Converte uma `String` Rust numa `*mut c_char` que o Kotlin le via JNI e
/// DEVE devolver com `free_rust_string` (ver essa fn). Usado pelas funcoes
/// de listagem SMB e pelo probe de HTTP — todas retornam uma unica linha de
/// texto (erro) ou multiplas linhas separadas por `\n` (listagens).
fn string_to_c_char(s: String) -> *mut std::os::raw::c_char {
    // Um NUL embutido so poderia vir de um nome de arquivo/share ridiculo;
    // CString::new falharia nesse caso — troca por um placeholder em vez de
    // propagar o erro (essa funcao nao tem como retornar Result para o C ABI).
    std::ffi::CString::new(s)
        .unwrap_or_else(|_| {
            std::ffi::CString::new("ERROR:UNKNOWN:nome invalido (NUL embutido)").unwrap()
        })
        .into_raw()
}

/// Returns a failure as `ERROR:<CODE>:<detail>` (see `protocols::error_code`):
/// Kotlin shows a translated message for `<CODE>` and logs `<detail>`.
fn error_to_c_char(detail: impl std::fmt::Display) -> *mut std::os::raw::c_char {
    string_to_c_char(protocols::error_code::to_wire(&detail.to_string()))
}

/// Libera uma string retornada por `smb_list_shares`, `smb_list_directory`,
/// `probe_http_url` ou `read_media_metadata`/`smb_read_metadata`/
/// `ftp_read_metadata`/`sftp_read_metadata`. Toda `*mut c_char` que este
/// bridge retorna (exceto via parametros `out`) precisa passar por aqui —
/// sem isso, vaza memoria do lado Rust a cada chamada.
#[no_mangle]
pub extern "C" fn free_rust_string(ptr: *mut std::os::raw::c_char) {
    if ptr.is_null() {
        return;
    }
    unsafe {
        drop(std::ffi::CString::from_raw(ptr));
    }
}

fn set_last_playback_error(msg: String) {
    let now_ms = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_millis() as u64)
        .unwrap_or(0);
    let session_id = core::log::get_session_id();
    ERROR_RING.push(msg, now_ms, session_id);
}

/// Consome (le e limpa) o erro do ultimo load() que falhou, ou nulo se nao houve nenhum desde
/// a ultima chamada. Kotlin faz polling disto pra mostrar um Toast — antes o erro so ia pro logcat.
/// Retorno (se nao nulo) precisa ser liberado com `free_rust_string`.
#[no_mangle]
pub extern "C" fn take_last_playback_error() -> *mut std::os::raw::c_char {
    match ERROR_RING.take_latest_unconsumed() {
        Some(msg) => string_to_c_char(msg),
        None => std::ptr::null_mut(),
    }
}

/// Retorna o total de erros registrados no anel circular na sessão.
#[no_mangle]
pub extern "C" fn get_playback_error_count() -> i32 {
    ERROR_RING.count() as i32
}

/// F4: todos os erros do anel circular (não
/// destrutivo, ao contrário de `take_last_playback_error`), serializados como TSV — uma linha
/// por erro, ver `ErrorRingBuffer::all_as_tsv`. Retorna string vazia (nunca nulo) se não há
/// erros. Retorno precisa ser liberado com `free_rust_string`.
#[no_mangle]
pub extern "C" fn get_all_playback_errors() -> *mut std::os::raw::c_char {
    string_to_c_char(ERROR_RING.all_as_tsv())
}

// ============================================================================
// Lock-free Playback Preferences (T7.6, Audio, Subtitle, Speed)
// Decoupled from CONTROLLER mutex to prevent UI/render thread ANR deadlocks.
// ============================================================================

static PREFERRED_SUBTITLE_LANGUAGE: Lazy<RwLock<Option<String>>> = Lazy::new(|| RwLock::new(None));
static DESIRED_AUDIO_TRACK: AtomicU32 = AtomicU32::new(0);
static PLAYBACK_SPEED_BITS: AtomicU32 = AtomicU32::new(0x3F800000); // 1.0f32
static SUBTITLE_OFFSET_MS: AtomicI64 = AtomicI64::new(0);

fn apply_playback_preferences_before_load(controller: &mut PlaybackController) {
    if let Ok(pref) = PREFERRED_SUBTITLE_LANGUAGE.read() {
        if let Some(ref l) = *pref {
            controller.set_preferred_subtitle_language(l);
        } else {
            controller.set_preferred_subtitle_language("");
        }
    }
    let desired_audio = DESIRED_AUDIO_TRACK.load(Ordering::Relaxed) as usize;
    controller.select_audio_track(desired_audio);
    let speed = f32::from_bits(PLAYBACK_SPEED_BITS.load(Ordering::Relaxed));
    controller.set_speed(speed);
    let offset_ms = SUBTITLE_OFFSET_MS.load(Ordering::Relaxed);
    controller.set_subtitle_offset_ms(offset_ms);
}

/// T6.4: inicia playback de um arquivo via SMB. Recebe host/share/caminho/
/// credenciais como parametros SEPARADOS (nunca uma URI unica com a senha
/// embutida cruzando a fronteira JNI) — o Kotlin resolve as credenciais
/// salvas em `EncryptedSharedPreferences` (ver `SmbCredentialStore.kt`) e
/// chama isto na hora de tocar, sem nunca montar uma string
/// `smb://user:pass@host/...` em nenhum lugar persistido (doc, secao 6,
/// aviso "Credenciais"). A URI interna com credenciais (ver
/// `protocols::smb::uri`) so existe depois disso, dentro da memoria do
/// processo Rust (`PlaybackController::current_path`), nunca logada por
/// inteiro nem devolvida ao Kotlin.
#[no_mangle]
pub extern "C" fn start_smb_playback(
    host: *const std::os::raw::c_char,
    port: i32,
    share: *const std::os::raw::c_char,
    path: *const std::os::raw::c_char,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    domain: *const std::os::raw::c_char,
    start_time_sec: f32,
) {
    // Cancela qualquer geracao de scrub-strip em andamento ANTES de despachar o load —
    // reduz a janela em que generate_strip_hw pode disputar SESSION_SETUP_LOCK com o setup
    // do decoder principal (decoder.rs:8-17, achado real em hardware Quest 3). Chamado aqui,
    // sincronamente na thread que recebeu o JNI, pra sinalizar o mais cedo possivel.
    core::thumbnail::cancel_strip_generation();
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return,
        };
        let share = match cstr_to_string(share) {
            Some(s) => s,
            None => return,
        };
        let path = match cstr_to_string(path) {
            Some(s) => s,
            None => return,
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        let domain = cstr_to_string(domain).unwrap_or_default();
        protocols::smb::SmbTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            share,
            path,
            username,
            password,
            domain,
        }
    };

    let seq = begin_player_command(PRIMARY_HANDLE, true);
    spawn_loading(move || {
        let internal_uri = target.to_internal();
        unsafe {
            log(
                4,
                &format!(
                    "Loading SMB video: {}",
                    protocols::smb::redact(&internal_uri)
                ),
            );
        }

        if let Ok(mut controller) = CONTROLLER.lock() {
            if !is_latest_player_command(PRIMARY_INDEX, seq) {
                return;
            }
            reset_3d_mode();
            reset_quality_for_new_video();
            controller.stop();
            apply_playback_preferences_before_load(&mut controller);
            if let Err(e) = controller.load_at(&internal_uri, f64::from(start_time_sec)) {
                unsafe {
                    log(6, &format!("Error loading SMB video: {:?}", e));
                }
                set_last_playback_error(format!("{:?}", e));
                set_quality_content_fps(0.0);
                clear_network_source_after_failed_load(PRIMARY_HANDLE, seq);
            } else {
                apply_screen_mode_after_load(&controller);
                set_quality_content_fps(controller.video_fps());
                unsafe {
                    log(4, "SMB video loaded successfully!");
                }
            }
        }
    });
}

/// T6.1/T6.4: lista os shares de um servidor. Tambem serve como "testar
/// conexao"/"status de conexao" da UI — se isto tem sucesso, autenticacao e
/// conectividade estao OK. Chamada BLOQUEANTE (I/O de rede sincrono) —
/// Kotlin deve chamar isto de uma coroutine em `Dispatchers.IO`, nunca da UI
/// thread. Retorna as shares separadas por `\n`, ou `"ERROR:<CODE>:<mensagem>"`.
#[no_mangle]
pub extern "C" fn smb_list_shares(
    host: *const std::os::raw::c_char,
    port: i32,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    domain: *const std::os::raw::c_char,
) -> *mut std::os::raw::c_char {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return error_to_c_char("host invalido"),
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        let domain = cstr_to_string(domain).unwrap_or_default();
        protocols::smb::SmbTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            share: String::new(),
            path: String::new(),
            username,
            password,
            domain,
        }
    };

    match protocols::smb::list_shares(&target) {
        Ok(shares) => string_to_c_char(shares.join("\n")),
        Err(e) => error_to_c_char(e),
    }
}

/// T6.1/T6.4: lista um diretorio dentro de um share (navegacao do file
/// browser SMB). `path` vazio = raiz do share. Chamada BLOQUEANTE, mesma
/// ressalva de `smb_list_shares`. Cada linha do retorno e
/// `nome\t{0|1}\ttamanho` (1 = diretorio), ou `"ERROR:<CODE>:<mensagem>"`.
#[no_mangle]
pub extern "C" fn smb_list_directory(
    host: *const std::os::raw::c_char,
    port: i32,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    domain: *const std::os::raw::c_char,
    share: *const std::os::raw::c_char,
    path: *const std::os::raw::c_char,
) -> *mut std::os::raw::c_char {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return error_to_c_char("host invalido"),
        };
        let share = match cstr_to_string(share) {
            Some(s) => s,
            None => return error_to_c_char("share invalido"),
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        let domain = cstr_to_string(domain).unwrap_or_default();
        protocols::smb::SmbTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            share,
            path: String::new(),
            username,
            password,
            domain,
        }
    };
    let path = unsafe { cstr_to_string(path).unwrap_or_default() };

    match protocols::smb::list_directory(&target, &path) {
        Ok(entries) => {
            let lines: Vec<String> = entries
                .into_iter()
                .map(|e| {
                    format!(
                        "{}\t{}\t{}\t{}",
                        e.name,
                        if e.is_dir { 1 } else { 0 },
                        e.size,
                        e.mtime
                    )
                })
                .collect();
            string_to_c_char(lines.join("\n"))
        }
        Err(e) => error_to_c_char(e),
    }
}

// A JNI scan cannot see its coroutine being cancelled; Kotlin forwards the cancellation through
// `cancel_folder_scan` with the token it passed to the scan.
static FOLDER_SCAN_CANCELS: std::sync::LazyLock<media_logic::cancel_registry::CancelRegistry> =
    std::sync::LazyLock::new(|| {
        media_logic::cancel_registry::CancelRegistry::new(std::time::Duration::from_secs(60))
    });

fn folder_scan_to_wire(
    cancel_token: u64,
    scan: impl FnOnce(
        media_logic::session::InterruptHandle,
    ) -> Result<protocols::folder_scan::ScanResult, String>,
) -> *mut std::os::raw::c_char {
    let guard = FOLDER_SCAN_CANCELS.register(cancel_token);
    match scan(guard.handle().clone()) {
        Ok(result) => string_to_c_char(format!(
            "{}\t{}",
            result.has_media as i32, result.completed_fully as i32
        )),
        Err(e) => error_to_c_char(e),
    }
}

/// Stops the `*_scan_folder_has_media` call running under `cancel_token`, or the next one to
/// start with it. Token `0` is never cancelled.
#[no_mangle]
pub extern "C" fn cancel_folder_scan(cancel_token: u64) {
    FOLDER_SCAN_CANCELS.cancel(cancel_token);
}

/// Poda de pastas vazias (rede) — varredura recursiva "esta pasta tem alguma midia
/// reproduzivel?" (ver `protocols::smb::scan_has_media`/`protocols::folder_scan`), UMA
/// conexao para toda a subarvore, sem limite de profundidade fixo, com deadline de
/// seguranca de 10s. Chamada BLOQUEANTE (pode levar ate o deadline inteiro numa
/// arvore vazia grande) — Kotlin SEMPRE de `Dispatchers.IO`, nunca da UI thread.
/// Retorna `"{0|1}\t{0|1}"` (has_media\tcompleted_fully) ou `"ERROR:<CODE>:<mensagem>"`.
/// `cancel_token` (0 = none) lets `cancel_folder_scan` stop it between listings.
#[no_mangle]
pub extern "C" fn smb_scan_folder_has_media(
    host: *const std::os::raw::c_char,
    port: i32,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    domain: *const std::os::raw::c_char,
    share: *const std::os::raw::c_char,
    path: *const std::os::raw::c_char,
    cancel_token: u64,
) -> *mut std::os::raw::c_char {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return error_to_c_char("host invalido"),
        };
        let share = match cstr_to_string(share) {
            Some(s) => s,
            None => return error_to_c_char("share invalido"),
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        let domain = cstr_to_string(domain).unwrap_or_default();
        protocols::smb::SmbTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            share,
            path: String::new(),
            username,
            password,
            domain,
        }
    };
    let path = unsafe { cstr_to_string(path).unwrap_or_default() };

    folder_scan_to_wire(cancel_token, |cancel| {
        protocols::smb::scan_has_media(&target, &path, cancel)
    })
}

/// T6.4: inicia playback de um arquivo via FTP. Mesma logica de
/// `start_smb_playback` (credenciais como parametros separados, nunca uma
/// URI unica cruzando o JNI) — ver esse comentario para a justificativa
/// completa, identica aqui.
#[no_mangle]
pub extern "C" fn start_ftp_playback(
    host: *const std::os::raw::c_char,
    port: i32,
    path: *const std::os::raw::c_char,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    start_time_sec: f32,
) {
    // Ver comentario em start_smb_playback.
    core::thumbnail::cancel_strip_generation();
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return,
        };
        let path = match cstr_to_string(path) {
            Some(s) => s,
            None => return,
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        protocols::ftp::FtpTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            path,
            username,
            password,
        }
    };

    let seq = begin_player_command(PRIMARY_HANDLE, true);
    spawn_loading(move || {
        let internal_uri = target.to_internal();
        unsafe {
            log(
                4,
                &format!(
                    "Loading FTP video: {}",
                    protocols::ftp::redact(&internal_uri)
                ),
            );
        }

        if let Ok(mut controller) = CONTROLLER.lock() {
            if !is_latest_player_command(PRIMARY_INDEX, seq) {
                return;
            }
            reset_3d_mode();
            reset_quality_for_new_video();
            controller.stop();
            apply_playback_preferences_before_load(&mut controller);
            if let Err(e) = controller.load_at(&internal_uri, f64::from(start_time_sec)) {
                unsafe {
                    log(6, &format!("Error loading FTP video: {:?}", e));
                }
                set_last_playback_error(format!("{:?}", e));
                set_quality_content_fps(0.0);
                clear_network_source_after_failed_load(PRIMARY_HANDLE, seq);
            } else {
                apply_screen_mode_after_load(&controller);
                set_quality_content_fps(controller.video_fps());
                unsafe {
                    log(4, "FTP video loaded successfully!");
                }
            }
        }
    });
}

/// T6.1/T6.4: lista um diretorio num servidor FTP (tambem serve de "testar
/// conexao"). Chamada BLOQUEANTE, mesma ressalva de `smb_list_shares` —
/// Kotlin SEMPRE de `Dispatchers.IO`. Cada linha do retorno e
/// `nome\t{0|1}\ttamanho` (1 = diretorio), ou `"ERROR:<CODE>:<mensagem>"`.
#[no_mangle]
pub extern "C" fn ftp_list_directory(
    host: *const std::os::raw::c_char,
    port: i32,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    path: *const std::os::raw::c_char,
) -> *mut std::os::raw::c_char {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return error_to_c_char("host invalido"),
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        protocols::ftp::FtpTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            path: String::new(),
            username,
            password,
        }
    };
    let path = unsafe { cstr_to_string(path).unwrap_or_default() };

    match protocols::ftp::list_directory(&target, &path) {
        Ok(entries) => {
            let lines: Vec<String> = entries
                .into_iter()
                .map(|e| {
                    format!(
                        "{}\t{}\t{}\t{}",
                        e.name,
                        if e.is_dir { 1 } else { 0 },
                        e.size,
                        e.mtime
                    )
                })
                .collect();
            string_to_c_char(lines.join("\n"))
        }
        Err(e) => error_to_c_char(e),
    }
}

/// Poda de pastas vazias (rede) — ver comentario de `smb_scan_folder_has_media`,
/// mesmo contrato de entrada/saida, aqui para `protocols::ftp::scan_has_media`.
#[no_mangle]
pub extern "C" fn ftp_scan_folder_has_media(
    host: *const std::os::raw::c_char,
    port: i32,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    path: *const std::os::raw::c_char,
    cancel_token: u64,
) -> *mut std::os::raw::c_char {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return error_to_c_char("host invalido"),
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        protocols::ftp::FtpTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            path: String::new(),
            username,
            password,
        }
    };
    let path = unsafe { cstr_to_string(path).unwrap_or_default() };

    folder_scan_to_wire(cancel_token, |cancel| {
        protocols::ftp::scan_has_media(&target, &path, cancel)
    })
}

/// T6.4: inicia playback de um arquivo via SFTP. Mesma logica de
/// `start_ftp_playback`/`start_smb_playback` (credenciais como parametros
/// separados). `private_key` e o CONTEUDO PEM (nao um caminho de arquivo —
/// ver `protocols::sftp::uri`), ponteiro nulo ou string vazia = autenticacao
/// por senha em vez de chave.
#[no_mangle]
pub extern "C" fn start_sftp_playback(
    host: *const std::os::raw::c_char,
    port: i32,
    path: *const std::os::raw::c_char,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    private_key: *const std::os::raw::c_char,
    expected_fingerprint: *const std::os::raw::c_char,
    start_time_sec: f32,
) {
    // Ver comentario em start_smb_playback.
    core::thumbnail::cancel_strip_generation();
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return,
        };
        let path = match cstr_to_string(path) {
            Some(s) => s,
            None => return,
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        let private_key = cstr_to_string(private_key).filter(|s| !s.is_empty());
        let expected_fingerprint = cstr_to_string(expected_fingerprint).filter(|s| !s.is_empty());
        protocols::sftp::SftpTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            path,
            username,
            password,
            private_key,
            expected_fingerprint,
        }
    };
    if let Err(e) = target.validate() {
        unsafe {
            log(6, &format!("Error loading SFTP video: {e}"));
        }
        set_last_playback_error(e);
        return;
    }

    let seq = begin_player_command(PRIMARY_HANDLE, true);
    spawn_loading(move || {
        let internal_uri = target.to_internal();
        unsafe {
            log(
                4,
                &format!(
                    "Loading SFTP video: {}",
                    protocols::sftp::redact(&internal_uri)
                ),
            );
        }

        if let Ok(mut controller) = CONTROLLER.lock() {
            if !is_latest_player_command(PRIMARY_INDEX, seq) {
                return;
            }
            reset_3d_mode();
            reset_quality_for_new_video();
            controller.stop();
            apply_playback_preferences_before_load(&mut controller);
            if let Err(e) = controller.load_at(&internal_uri, f64::from(start_time_sec)) {
                unsafe {
                    log(6, &format!("Error loading SFTP video: {:?}", e));
                }
                set_last_playback_error(format!("{:?}", e));
                set_quality_content_fps(0.0);
                clear_network_source_after_failed_load(PRIMARY_HANDLE, seq);
            } else {
                apply_screen_mode_after_load(&controller);
                set_quality_content_fps(controller.video_fps());
                unsafe {
                    log(4, "SFTP video loaded successfully!");
                }
            }
        }
    });
}

/// T6.2/T6.4: lista um diretorio num servidor SFTP (tambem serve de "testar
/// conexao"). Chamada BLOQUEANTE, mesma ressalva de `smb_list_shares`.
/// Mesmo formato de retorno de `ftp_list_directory`.
#[no_mangle]
pub extern "C" fn sftp_list_directory(
    host: *const std::os::raw::c_char,
    port: i32,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    private_key: *const std::os::raw::c_char,
    expected_fingerprint: *const std::os::raw::c_char,
    path: *const std::os::raw::c_char,
) -> *mut std::os::raw::c_char {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return error_to_c_char("host invalido"),
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        let private_key = cstr_to_string(private_key).filter(|s| !s.is_empty());
        let expected_fingerprint = cstr_to_string(expected_fingerprint).filter(|s| !s.is_empty());
        protocols::sftp::SftpTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            path: String::new(),
            username,
            password,
            private_key,
            expected_fingerprint,
        }
    };
    if let Err(e) = target.validate() {
        return error_to_c_char(e);
    }
    let path = unsafe { cstr_to_string(path).unwrap_or_default() };

    match protocols::sftp::list_directory(&target, &path) {
        Ok(entries) => {
            let lines: Vec<String> = entries
                .into_iter()
                .map(|e| {
                    format!(
                        "{}\t{}\t{}\t{}",
                        e.name,
                        if e.is_dir { 1 } else { 0 },
                        e.size,
                        e.mtime
                    )
                })
                .collect();
            string_to_c_char(lines.join("\n"))
        }
        Err(e) => error_to_c_char(e),
    }
}

/// Poda de pastas vazias (rede) — ver comentario de `smb_scan_folder_has_media`,
/// mesmo contrato de entrada/saida, aqui para `protocols::sftp::scan_has_media`.
#[no_mangle]
pub extern "C" fn sftp_scan_folder_has_media(
    host: *const std::os::raw::c_char,
    port: i32,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    private_key: *const std::os::raw::c_char,
    expected_fingerprint: *const std::os::raw::c_char,
    path: *const std::os::raw::c_char,
    cancel_token: u64,
) -> *mut std::os::raw::c_char {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return error_to_c_char("host invalido"),
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        let private_key = cstr_to_string(private_key).filter(|s| !s.is_empty());
        let expected_fingerprint = cstr_to_string(expected_fingerprint).filter(|s| !s.is_empty());
        protocols::sftp::SftpTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            path: String::new(),
            username,
            password,
            private_key,
            expected_fingerprint,
        }
    };
    if let Err(e) = target.validate() {
        return error_to_c_char(e);
    }
    let path = unsafe { cstr_to_string(path).unwrap_or_default() };

    folder_scan_to_wire(cancel_token, |cancel| {
        protocols::sftp::scan_has_media(&target, &path, cancel)
    })
}

/// T6.2 / #57: Consulta o fingerprint SHA-256 da host key do servidor SFTP (TOFU) sem autenticar.
#[no_mangle]
pub extern "C" fn sftp_probe_host_key(
    host: *const std::os::raw::c_char,
    port: i32,
) -> *mut std::os::raw::c_char {
    let host = match unsafe { cstr_to_string(host) } {
        Some(s) => s,
        None => return error_to_c_char("host invalido"),
    };
    let port = port.clamp(1, u16::MAX as i32) as u16;
    match protocols::sftp::probe_host_key(&host, port) {
        Ok(fp) => string_to_c_char(fp),
        Err(e) => error_to_c_char(e),
    }
}

/// Drops the pooled SMB/SFTP/FTP/NFS sessions of a server (called when the user removes it).
/// Does not block: the sessions are closed in the background.
#[no_mangle]
pub extern "C" fn smb_close_pooled_sessions(host: *const std::os::raw::c_char, port: i32) {
    if let Some(host) = unsafe { cstr_to_string(host) } {
        protocols::smb::close_pooled_sessions(&host, port.clamp(1, u16::MAX as i32) as u16);
    }
}

#[no_mangle]
pub extern "C" fn sftp_close_pooled_sessions(host: *const std::os::raw::c_char, port: i32) {
    if let Some(host) = unsafe { cstr_to_string(host) } {
        protocols::sftp::close_pooled_sessions(&host, port.clamp(1, u16::MAX as i32) as u16);
    }
}

#[no_mangle]
pub extern "C" fn ftp_close_pooled_sessions(host: *const std::os::raw::c_char, port: i32) {
    if let Some(host) = unsafe { cstr_to_string(host) } {
        protocols::ftp::close_pooled_sessions(&host, port.clamp(1, u16::MAX as i32) as u16);
    }
}

#[no_mangle]
pub extern "C" fn nfs_close_pooled_sessions(host: *const std::os::raw::c_char, port: i32) {
    if let Some(host) = unsafe { cstr_to_string(host) } {
        protocols::nfs::close_pooled_sessions(&host, port.clamp(1, u16::MAX as i32) as u16);
    }
}

/// T5.1/T5.4: Inicia playback de vídeo a partir de um compartilhamento NFS.
#[no_mangle]
pub extern "C" fn start_nfs_playback(
    host: *const std::os::raw::c_char,
    port: i32,
    export_path: *const std::os::raw::c_char,
    file_path: *const std::os::raw::c_char,
    version: i32,
    start_time_sec: f32,
) {
    // Ver comentario em start_smb_playback.
    core::thumbnail::cancel_strip_generation();
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return,
        };
        let export_path = match cstr_to_string(export_path) {
            Some(s) => s,
            None => return,
        };
        let file_path = match cstr_to_string(file_path) {
            Some(s) => s,
            None => return,
        };
        protocols::nfs::NfsTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            export_path,
            file_path,
            version: version.clamp(3, 4) as u8,
        }
    };

    let seq = begin_player_command(PRIMARY_HANDLE, true);
    spawn_loading(move || {
        let internal_uri = target.to_internal();
        unsafe {
            log(
                4,
                &format!(
                    "Loading NFS video: {}",
                    protocols::nfs::redact(&internal_uri)
                ),
            );
        }

        if let Ok(mut controller) = CONTROLLER.lock() {
            if !is_latest_player_command(PRIMARY_INDEX, seq) {
                return;
            }
            reset_3d_mode();
            reset_quality_for_new_video();
            controller.stop();
            apply_playback_preferences_before_load(&mut controller);
            if let Err(e) = controller.load_at(&internal_uri, f64::from(start_time_sec)) {
                unsafe {
                    log(6, &format!("Error loading NFS video: {:?}", e));
                }
                set_last_playback_error(format!("{:?}", e));
                set_quality_content_fps(0.0);
                clear_network_source_after_failed_load(PRIMARY_HANDLE, seq);
            } else {
                apply_screen_mode_after_load(&controller);
                set_quality_content_fps(controller.video_fps());
                unsafe {
                    log(4, "NFS video loaded successfully!");
                }
            }
        }
    });
}

/// T5.2/T5.4: Lista arquivos e pastas num servidor NFS. Chamada BLOQUEANTE.
#[no_mangle]
pub extern "C" fn nfs_list_directory(
    host: *const std::os::raw::c_char,
    port: i32,
    export_path: *const std::os::raw::c_char,
    dir_path: *const std::os::raw::c_char,
    version: i32,
) -> *mut std::os::raw::c_char {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return error_to_c_char("host invalido"),
        };
        let export_path = match cstr_to_string(export_path) {
            Some(s) => s,
            None => return error_to_c_char("export_path invalido"),
        };
        protocols::nfs::NfsTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            export_path,
            file_path: String::new(),
            version: version.clamp(3, 4) as u8,
        }
    };
    let dir_path = unsafe { cstr_to_string(dir_path).unwrap_or_default() };

    match protocols::nfs::list_directory(&target, &dir_path) {
        Ok(entries) => {
            let lines: Vec<String> = entries
                .into_iter()
                .map(|e| {
                    format!(
                        "{}\t{}\t{}\t{}",
                        e.name,
                        if e.is_dir { 1 } else { 0 },
                        e.size,
                        e.mtime
                    )
                })
                .collect();
            string_to_c_char(lines.join("\n"))
        }
        Err(e) => error_to_c_char(e),
    }
}

/// Poda de pastas vazias (rede) — ver comentario de `smb_scan_folder_has_media`,
/// mesmo contrato de entrada/saida, aqui para `protocols::nfs::scan_has_media`.
#[no_mangle]
pub extern "C" fn nfs_scan_folder_has_media(
    host: *const std::os::raw::c_char,
    port: i32,
    export_path: *const std::os::raw::c_char,
    dir_path: *const std::os::raw::c_char,
    version: i32,
    cancel_token: u64,
) -> *mut std::os::raw::c_char {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return error_to_c_char("host invalido"),
        };
        let export_path = match cstr_to_string(export_path) {
            Some(s) => s,
            None => return error_to_c_char("export_path invalido"),
        };
        protocols::nfs::NfsTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            export_path,
            file_path: String::new(),
            version: version.clamp(3, 4) as u8,
        }
    };
    let dir_path = unsafe { cstr_to_string(dir_path).unwrap_or_default() };

    folder_scan_to_wire(cancel_token, |cancel| {
        protocols::nfs::scan_has_media(&target, &dir_path, cancel)
    })
}

/// T5.2/T5.4: Lista exports disponíveis num servidor NFS. Chamada BLOQUEANTE.
#[no_mangle]
pub extern "C" fn nfs_list_exports(
    host: *const std::os::raw::c_char,
    port: i32,
) -> *mut std::os::raw::c_char {
    let host = match unsafe { cstr_to_string(host) } {
        Some(s) => s,
        None => return error_to_c_char("host invalido"),
    };
    let port = port.clamp(1, u16::MAX as i32) as u16;

    match protocols::nfs::list_exports(&host, port) {
        Ok(exports) => string_to_c_char(exports.join("\n")),
        Err(e) => error_to_c_char(e),
    }
}

/// T3.1/T3.2: Inicia playback de vídeo a partir de um servidor WebDAV.
#[no_mangle]
pub extern "C" fn start_webdav_playback(
    host: *const std::os::raw::c_char,
    port: i32,
    base_path: *const std::os::raw::c_char,
    file_path: *const std::os::raw::c_char,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    use_https: i32,
    accept_invalid_certs: i32,
    start_time_sec: f32,
) {
    // Ver comentario em start_smb_playback.
    core::thumbnail::cancel_strip_generation();
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return,
        };
        let base_path = match cstr_to_string(base_path) {
            Some(s) => s,
            None => return,
        };
        let file_path = match cstr_to_string(file_path) {
            Some(s) => s,
            None => return,
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        protocols::webdav::WebdavTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            base_path,
            file_path,
            username,
            password,
            use_https: use_https != 0,
            accept_invalid_certs: accept_invalid_certs != 0,
        }
    };

    let seq = begin_player_command(PRIMARY_HANDLE, true);
    spawn_loading(move || {
        let internal_uri = target.to_internal();
        unsafe {
            log(
                4,
                &format!(
                    "Loading WebDAV video: {}",
                    protocols::webdav::redact(&internal_uri)
                ),
            );
        }

        if let Ok(mut controller) = CONTROLLER.lock() {
            if !is_latest_player_command(PRIMARY_INDEX, seq) {
                return;
            }
            reset_3d_mode();
            reset_quality_for_new_video();
            controller.stop();
            apply_playback_preferences_before_load(&mut controller);
            if let Err(e) = controller.load_at(&internal_uri, f64::from(start_time_sec)) {
                unsafe {
                    log(6, &format!("Error loading WebDAV video: {:?}", e));
                }
                set_last_playback_error(format!("{:?}", e));
                set_quality_content_fps(0.0);
                clear_network_source_after_failed_load(PRIMARY_HANDLE, seq);
            } else {
                apply_screen_mode_after_load(&controller);
                set_quality_content_fps(controller.video_fps());
                unsafe {
                    log(4, "WebDAV video loaded successfully!");
                }
            }
        }
    });
}

/// T3.1: Lista arquivos e pastas num servidor WebDAV via PROPFIND Depth: 1. Chamada BLOQUEANTE.
#[no_mangle]
pub extern "C" fn webdav_list_directory(
    host: *const std::os::raw::c_char,
    port: i32,
    base_path: *const std::os::raw::c_char,
    dir_path: *const std::os::raw::c_char,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    use_https: i32,
    accept_invalid_certs: i32,
) -> *mut std::os::raw::c_char {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return error_to_c_char("host invalido"),
        };
        let base_path = match cstr_to_string(base_path) {
            Some(s) => s,
            None => return error_to_c_char("base_path invalido"),
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        protocols::webdav::WebdavTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            base_path,
            file_path: String::new(),
            username,
            password,
            use_https: use_https != 0,
            accept_invalid_certs: accept_invalid_certs != 0,
        }
    };
    let dir_path = unsafe { cstr_to_string(dir_path).unwrap_or_default() };

    match protocols::webdav::list_directory(&target, &dir_path) {
        Ok(entries) => {
            let lines: Vec<String> = entries
                .into_iter()
                .map(|e| {
                    format!(
                        "{}\t{}\t{}\t{}",
                        e.name,
                        if e.is_dir { 1 } else { 0 },
                        e.size,
                        e.mtime
                    )
                })
                .collect();
            string_to_c_char(lines.join("\n"))
        }
        Err(e) => error_to_c_char(e),
    }
}

/// Poda de pastas vazias (rede) — ver comentario de `smb_scan_folder_has_media`,
/// mesmo contrato de entrada/saida, aqui para `protocols::webdav::scan_has_media`.
#[no_mangle]
pub extern "C" fn webdav_scan_folder_has_media(
    host: *const std::os::raw::c_char,
    port: i32,
    base_path: *const std::os::raw::c_char,
    dir_path: *const std::os::raw::c_char,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    use_https: i32,
    accept_invalid_certs: i32,
    cancel_token: u64,
) -> *mut std::os::raw::c_char {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return error_to_c_char("host invalido"),
        };
        let base_path = match cstr_to_string(base_path) {
            Some(s) => s,
            None => return error_to_c_char("base_path invalido"),
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        protocols::webdav::WebdavTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            base_path,
            file_path: String::new(),
            username,
            password,
            use_https: use_https != 0,
            accept_invalid_certs: accept_invalid_certs != 0,
        }
    };
    let dir_path = unsafe { cstr_to_string(dir_path).unwrap_or_default() };

    folder_scan_to_wire(cancel_token, |cancel| {
        protocols::webdav::scan_has_media(&target, &dir_path, cancel)
    })
}

/// T10.1: Varredura de servidores na rede local (mDNS + SSDP). Chamada BLOQUEANTE.
/// Retorna linhas separadas por '\n': "PROTOCOL\tNAME\tHOST\tPORT\tPATH"
#[no_mangle]
pub extern "C" fn discovery_scan_network(timeout_ms: u32) -> *mut std::os::raw::c_char {
    let servers = protocols::discovery::scan_local_network(timeout_ms as u64);
    let lines: Vec<String> = servers
        .into_iter()
        .map(|s| {
            format!(
                "{}\t{}\t{}\t{}\t{}",
                s.protocol, s.name, s.host, s.port, s.path
            )
        })
        .collect();
    string_to_c_char(lines.join("\n"))
}

/// T7.2: Obtém o Device Description XML de um servidor DLNA e retorna detalhes (friendlyName, controlURL, icon).
/// Chamada BLOQUEANTE. Retorna "OK\t{friendlyName}\t{controlURL}\t{iconUrl}" ou "ERROR:<CODE>:<msg>".
#[no_mangle]
pub extern "C" fn dlna_get_device_description(
    location: *const std::os::raw::c_char,
) -> *mut std::os::raw::c_char {
    let location_str = match unsafe { cstr_to_string(location) } {
        Some(s) => s,
        None => return error_to_c_char("location invalida"),
    };

    match protocols::dlna::fetch_device_description(&location_str) {
        Ok(dev) => string_to_c_char(format!(
            "OK\t{}\t{}\t{}",
            dev.friendly_name,
            dev.control_url,
            dev.icon_url.unwrap_or_default()
        )),
        Err(e) => error_to_c_char(e),
    }
}

/// T7.3: Lista o conteúdo de um container DLNA via SOAP Browse.
/// Chamada BLOQUEANTE. Retorna linhas separadas por '\n':
/// "id\ttitle\t{is_container 0|1}\turl\tsize\tduration_sec\tresolution\tthumbnail_url"
#[no_mangle]
pub extern "C" fn dlna_browse_directory(
    control_url: *const std::os::raw::c_char,
    object_id: *const std::os::raw::c_char,
    start_index: u32,
    max_count: u32,
) -> *mut std::os::raw::c_char {
    let control_url = match unsafe { cstr_to_string(control_url) } {
        Some(s) => s,
        None => return error_to_c_char("control_url invalida"),
    };
    let object_id = unsafe { cstr_to_string(object_id).unwrap_or_else(|| "0".to_string()) };

    match protocols::dlna::browse_directory(&control_url, &object_id, start_index, max_count) {
        Ok(items) => {
            let lines: Vec<String> = items
                .into_iter()
                .map(|item| {
                    format!(
                        "{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}",
                        item.id,
                        item.title,
                        if item.is_container { 1 } else { 0 },
                        item.res_url.unwrap_or_default(),
                        item.size_bytes.map(|s| s as i64).unwrap_or(-1),
                        item.duration_sec
                            .map(|d| format!("{:.2}", d))
                            .unwrap_or_default(),
                        item.resolution.unwrap_or_default(),
                        item.album_art_url.unwrap_or_default()
                    )
                })
                .collect();
            string_to_c_char(lines.join("\n"))
        }
        Err(e) => error_to_c_char(e),
    }
}

/// T8.1/T8.6: Faz o probe de variantes de uma URL M3U8 Master Playlist.
/// Chamada BLOQUEANTE. Retorna linhas separadas por '\n': "index\tbandwidth\twidthxheight\tcodecs\turl"
#[no_mangle]
pub extern "C" fn hls_probe_variants(
    url: *const std::os::raw::c_char,
) -> *mut std::os::raw::c_char {
    let url_str = match unsafe { cstr_to_string(url) } {
        Some(s) => s,
        None => return error_to_c_char("URL invalida"),
    };

    match protocols::hls::fetch_and_probe_variants(&url_str) {
        Ok(variants) => {
            let lines: Vec<String> = variants
                .into_iter()
                .enumerate()
                .map(|(idx, v)| {
                    let res_str = v
                        .resolution
                        .map(|(w, h)| format!("{w}x{h}"))
                        .unwrap_or_else(|| "auto".to_string());
                    format!(
                        "{}\t{}\t{}\t{}\t{}",
                        idx,
                        v.bandwidth,
                        res_str,
                        v.codecs.unwrap_or_default(),
                        v.url
                    )
                })
                .collect();
            string_to_c_char(lines.join("\n"))
        }
        Err(e) => error_to_c_char(e),
    }
}

/// T2.1/T2.6: Faz o probe de representações de uma URL MPD (MPEG-DASH).
/// Chamada BLOQUEANTE. Retorna linhas separadas por '\n': "index\tbandwidth\twidthxheight\tcodecs\tid"
#[no_mangle]
pub extern "C" fn dash_probe_representations(
    url: *const std::os::raw::c_char,
) -> *mut std::os::raw::c_char {
    let url_str = match unsafe { cstr_to_string(url) } {
        Some(s) => s,
        None => return error_to_c_char("URL invalida"),
    };

    match protocols::dash::fetch_and_probe_representations(&url_str) {
        Ok(reps) => {
            let lines: Vec<String> = reps
                .into_iter()
                .enumerate()
                .map(|(idx, r)| {
                    let res_str = match (r.width, r.height) {
                        (Some(w), Some(h)) => format!("{w}x{h}"),
                        _ => "auto".to_string(),
                    };
                    format!(
                        "{}\t{}\t{}\t{}\t{}",
                        idx,
                        r.bandwidth,
                        res_str,
                        r.codecs.unwrap_or_default(),
                        r.id
                    )
                })
                .collect();
            string_to_c_char(lines.join("\n"))
        }
        Err(e) => error_to_c_char(e),
    }
}

/// T7.1: probe HEAD-based de uma URL HTTP(S) — descobre ANTES de tocar se o
/// servidor suporta range requests (necessario pra seek) e o tamanho do
/// arquivo, para a UI poder avisar o usuario (doc, secao 7, aviso
/// explicito). Chamada BLOQUEANTE (rede sincrona) — chamar de
/// `Dispatchers.IO`. Retorno: `"OK\t{seekable 0|1}\t{content_length ou -1}"`
/// ou `"ERROR:<CODE>:<mensagem>"`.
#[no_mangle]
pub extern "C" fn probe_http_url(url: *const std::os::raw::c_char) -> *mut std::os::raw::c_char {
    let url = match unsafe { cstr_to_string(url) } {
        Some(s) => s,
        None => return error_to_c_char("URL invalida"),
    };
    let caps = protocols::http::probe(&url);
    if !caps.reachable {
        return error_to_c_char(
            caps.error
                .unwrap_or_else(|| format!("HTTP {}", caps.status)),
        );
    }
    string_to_c_char(format!(
        "OK\t{}\t{}",
        if caps.seekable { 1 } else { 0 },
        caps.content_length.map(|v| v as i64).unwrap_or(-1)
    ))
}

/// `start_video_playback`/`seek_video_playback`/`cycle_audio_track` sao
/// chamados via JNI a partir da UI thread do Android (botoes/seekbar).
/// `PlaybackController::stop()`/`load()`/`seek()` agora fazem `join()`
/// de verdade nas threads da sessao anterior (ver playback.rs) — mesmo
/// com timeouts internos para evitar bloqueio indefinido, isso ainda
/// pode levar alguns instantes. Rodar essa logica direto na UI thread
/// travaria o app inteiro (ANR) enquanto espera. Por isso essas 3
/// chamadas so despacham o trabalho para uma thread separada e retornam
/// imediatamente.
#[no_mangle]
pub extern "C" fn start_video_playback(path: *const std::os::raw::c_char, start_time_sec: f32) {
    // Ver comentario em start_smb_playback.
    core::thumbnail::cancel_strip_generation();
    if path.is_null() {
        return;
    }
    let c_str = unsafe { std::ffi::CStr::from_ptr(path) };
    let path_str = match c_str.to_str() {
        Ok(s) => s.to_string(),
        Err(_) => return,
    };

    let seq = begin_player_command(PRIMARY_HANDLE, is_network_source(&path_str));
    spawn_loading(move || {
        unsafe {
            log(4, &format!("Loading video: {}", path_str));
        }

        if let Ok(mut controller) = CONTROLLER.lock() {
            if !is_latest_player_command(PRIMARY_INDEX, seq) {
                return;
            }
            reset_3d_mode();
            reset_quality_for_new_video();
            controller.stop();
            apply_playback_preferences_before_load(&mut controller);
            if let Err(e) = controller.load_at(&path_str, f64::from(start_time_sec)) {
                unsafe {
                    log(6, &format!("Error loading video: {:?}", e));
                }
                set_last_playback_error(format!("{:?}", e));
                set_quality_content_fps(0.0);
                clear_network_source_after_failed_load(PRIMARY_HANDLE, seq);
            } else {
                apply_screen_mode_after_load(&controller);
                set_quality_content_fps(controller.video_fps());
                unsafe {
                    log(4, "Video loaded successfully!");
                }
            }
        }
    });
}

#[no_mangle]
pub extern "C" fn stop_video_playback() {
    let seq = begin_player_command(PRIMARY_HANDLE, false);
    if let Ok(mut qc) = QUALITY_CONTROLLER.lock() {
        qc.set_content_fps(0.0);
    }
    std::thread::spawn(move || {
        if let Ok(mut controller) = CONTROLLER.lock() {
            if is_latest_player_command(PRIMARY_INDEX, seq) {
                controller.stop();
            }
        }
    });
}

/// C-04: Zera o estado global do processo para evitar que uma nova sessão
/// herde modo de tela, contadores ou sessão anterior em processos em cache.
#[no_mangle]
pub extern "C" fn reset_process_state() {
    if let Ok(mut lock) = ACTIVE_LUT.write() {
        if lock.is_some() {
            *lock = None;
            LUT_GENERATION_COUNTER.fetch_add(1, Ordering::SeqCst);
        }
    }
    // The primary's bump makes every start still queued from the previous session stale; done
    // with the reset in one step for the same reason as in begin_player_command.
    let mut seq = 0;
    update_network_readers(|readers| {
        readers.reset();
        seq = next_player_command(PRIMARY_INDEX);
    });
    if let Ok(mut qc) = QUALITY_CONTROLLER.lock() {
        qc.set_content_fps(0.0);
    }
    if let Ok(mut controller) = CONTROLLER.try_lock() {
        if is_latest_player_command(PRIMARY_INDEX, seq) {
            controller.stop();
        }
    } else {
        std::thread::spawn(move || {
            if let Ok(mut controller) = CONTROLLER.lock() {
                if is_latest_player_command(PRIMARY_INDEX, seq) {
                    controller.stop();
                }
            }
        });
    }
    if let Ok(mut handles) = PLAYER_HANDLES.lock() {
        handles.reset();
    }
    for handle in (PRIMARY_HANDLE + 1)..MAX_PLAYERS as u32 {
        stop_video_playback_handle(handle);
    }
    LOADING_COUNT.store(0, std::sync::atomic::Ordering::SeqCst);
    FEEDBACK_EVENT.store(0, std::sync::atomic::Ordering::SeqCst);
    SCREEN_MODE.store(0, std::sync::atomic::Ordering::SeqCst);
    INITIAL_ORIENTATION_PENDING.store(false, std::sync::atomic::Ordering::SeqCst);
    INITIAL_ORIENTATION_YAW.store(0, std::sync::atomic::Ordering::SeqCst);
    INITIAL_ORIENTATION_PITCH.store(0, std::sync::atomic::Ordering::SeqCst);
    INITIAL_ORIENTATION_ROLL.store(0, std::sync::atomic::Ordering::SeqCst);
    SWAP_EYES.store(false, std::sync::atomic::Ordering::SeqCst);
    MONO_VIEW.store(false, std::sync::atomic::Ordering::SeqCst);
    KEYBOARD_ACTIVE.store(false, std::sync::atomic::Ordering::SeqCst);
    SCREEN_MODE_OVERRIDE.store(u32::MAX, std::sync::atomic::Ordering::SeqCst);
    LAST_FRAMES_DECODED.store(0, std::sync::atomic::Ordering::SeqCst);
    LAST_FRAMES_OUTPUT.store(0, std::sync::atomic::Ordering::SeqCst);
    LAST_FRAMES_DROPPED.store(0, std::sync::atomic::Ordering::SeqCst);
    LAST_NETWORK_BYTES.store(0, std::sync::atomic::Ordering::SeqCst);
    LAST_VIDEO_QUEUE_DEPTH.store(0, std::sync::atomic::Ordering::SeqCst);
    LAST_VIDEO_PRESENTATION_PENDING.store(0, std::sync::atomic::Ordering::SeqCst);
    LAST_NETWORK_LAST_BLOCK_FETCH_MS.store(0.0, std::sync::atomic::Ordering::SeqCst);
    LAST_NETWORK_LAST_BLOCK_MIBS.store(0.0, std::sync::atomic::Ordering::SeqCst);
    LAST_NETWORK_BLOCKS_FETCHED.store(0, std::sync::atomic::Ordering::SeqCst);
    LAST_NETWORK_BLOCKS_DISCARDED.store(0, std::sync::atomic::Ordering::SeqCst);
    LAST_NETWORK_FETCH_FAILURES.store(0, std::sync::atomic::Ordering::SeqCst);
    LAST_AUDIO_QUEUE_DEPTH.store(0, std::sync::atomic::Ordering::SeqCst);
    LAST_DECODE_ERROR_COUNT.store(0, std::sync::atomic::Ordering::SeqCst);
    LAST_DEMUX_CORRUPT_PACKET_COUNT.store(0, std::sync::atomic::Ordering::SeqCst);
    LAST_AUDIO_UNDERRUN_COUNT.store(0, std::sync::atomic::Ordering::SeqCst);
    LAST_SEEK_LATENCY_MS.store(0, std::sync::atomic::Ordering::SeqCst);
    LAST_AV_DRIFT_MS.store(0.0, std::sync::atomic::Ordering::SeqCst);
    DESIRED_AUDIO_TRACK.store(0, std::sync::atomic::Ordering::Relaxed);
    SUBTITLE_OFFSET_MS.store(0, std::sync::atomic::Ordering::Relaxed);
    PLAYBACK_SPEED_BITS.store(0x3F800000, std::sync::atomic::Ordering::Relaxed);
    LAST_VIDEO_HDR.store(0, Ordering::Relaxed);
    ERROR_RING.clear();
}

#[no_mangle]
pub extern "C" fn seek_video_playback(position: f32) {
    // Direcao do icone tem que sair ANTES do spawn_loading: depois do seek a
    // posicao corrente ja e a de destino. try_lock pra nunca atrasar a UI
    // thread — sem posicao conhecida o overlay so nao dispara.
    if let Ok(controller) = CONTROLLER.try_lock() {
        let (current, _) = controller.get_progress();
        emit_playback_feedback(if f64::from(position) >= current {
            FEEDBACK_SEEK_FORWARD
        } else {
            FEEDBACK_SEEK_BACKWARD
        });
    }

    spawn_loading(move || {
        if let Ok(mut controller) = CONTROLLER.lock() {
            if let Err(e) = controller.seek(position as f64) {
                unsafe {
                    log(6, &format!("Error seeking video: {e}"));
                }
                set_last_playback_error(e);
            }
        }
    });
}

// ============================================================================
// Player handles (#48): a second, video-only player for the second screen.
// Handle 0 is routed to the handle-less functions above, so its behaviour is unchanged.
// The secondary player stays muted and keeps none of the primary's global state (3D mode,
// quality controller, playback preferences, loading indicator, telemetry caches). Two things
// are shared on purpose: starting it cancels the primary's scrub-strip generation, and its
// errors go to the shared error ring under the current session id. A network source on this
// player pauses offline downloads like one on the primary (NETWORK_READERS keeps one entry per
// handle).
// ============================================================================

/// Reserves a secondary player handle; `u32::MAX` when every slot is taken.
#[no_mangle]
pub extern "C" fn playback_handle_allocate() -> u32 {
    PLAYER_HANDLES
        .lock()
        .ok()
        .and_then(|mut handles| handles.allocate())
        .unwrap_or(player_handles::INVALID_HANDLE)
}

/// Stops the handle's playback (in the background, releasing its decoder) and returns its
/// slot. 1 when freed; 0 for handle 0 or a handle that is not allocated.
#[no_mangle]
pub extern "C" fn playback_handle_free(handle: u32) -> u32 {
    let freed = PLAYER_HANDLES
        .lock()
        .is_ok_and(|mut handles| handles.free(handle));
    if freed {
        stop_video_playback_handle(handle);
    }
    freed as u32
}

/// 1 when the latest source started on a secondary handle failed to load; 0 while it loads or
/// plays, and for handle 0, whose errors only reach the error ring.
#[no_mangle]
pub extern "C" fn playback_handle_load_failed(handle: u32) -> u32 {
    secondary_controller(handle).is_some_and(|(index, _)| {
        let failed = SECONDARY_FAILED_SEQ[index].load(Ordering::SeqCst);
        failed != 0 && failed == PLAYER_COMMAND_SEQ[index].load(Ordering::SeqCst)
    }) as u32
}

/// Debug (docs/DEBUGGING.md): playback sessions alive across every handle, each holding a
/// video MediaCodec. Lock-free.
#[no_mangle]
pub extern "C" fn get_live_playback_session_count() -> u32 {
    core::playback::live_playback_sessions() as u32
}

fn next_player_command(index: usize) -> u64 {
    PLAYER_COMMAND_SEQ[index].fetch_add(1, Ordering::SeqCst) + 1
}

fn is_latest_player_command(index: usize, seq: u64) -> bool {
    PLAYER_COMMAND_SEQ[index].load(Ordering::SeqCst) == seq
}

#[no_mangle]
pub extern "C" fn start_video_playback_handle(
    handle: u32,
    path: *const std::os::raw::c_char,
    start_time_sec: f32,
) {
    let Some((index, controller)) = secondary_controller(handle) else {
        if handle == PRIMARY_HANDLE {
            start_video_playback(path, start_time_sec);
        }
        return;
    };
    if !PLAYER_HANDLES
        .lock()
        .is_ok_and(|handles| handles.is_allocated(handle))
    {
        unsafe {
            log(
                5,
                &format!("start_video_playback_handle: handle {handle} not allocated"),
            );
        }
        return;
    }
    let Some(path_str) = (unsafe { cstr_to_string(path) }) else {
        return;
    };
    // Same reason as in start_smb_playback: a strip generation in flight competes with the
    // decoder setup for SESSION_SETUP_LOCK.
    core::thumbnail::cancel_strip_generation();
    let seq = begin_player_command(handle, is_network_source(&path_str));
    std::thread::spawn(move || {
        let Ok(mut controller) = controller.lock() else {
            return;
        };
        if !is_latest_player_command(index, seq) {
            return;
        }
        controller.stop();
        unsafe {
            log(4, &format!("Loading video on handle {handle}: {path_str}"));
        }
        if let Err(e) = controller.load_at(&path_str, f64::from(start_time_sec)) {
            unsafe {
                log(6, &format!("Error loading video on handle {handle}: {e:?}"));
            }
            set_last_playback_error(format!("{e:?}"));
            SECONDARY_FAILED_SEQ[index].store(seq, Ordering::SeqCst);
            clear_network_source_after_failed_load(handle, seq);
        }
    });
}

#[no_mangle]
pub extern "C" fn stop_video_playback_handle(handle: u32) {
    let Some((index, controller)) = secondary_controller(handle) else {
        if handle == PRIMARY_HANDLE {
            stop_video_playback();
        }
        return;
    };
    let seq = begin_player_command(handle, false);
    std::thread::spawn(move || {
        if let Ok(mut controller) = controller.lock() {
            if is_latest_player_command(index, seq) {
                controller.stop();
            }
        }
    });
}

#[no_mangle]
pub extern "C" fn seek_video_playback_handle(handle: u32, position: f32) {
    let Some((_, controller)) = secondary_controller(handle) else {
        if handle == PRIMARY_HANDLE {
            seek_video_playback(position);
        }
        return;
    };
    std::thread::spawn(move || {
        if let Ok(mut controller) = controller.lock() {
            if let Err(e) = controller.seek(f64::from(position)) {
                unsafe {
                    log(6, &format!("Error seeking video on handle {handle}: {e}"));
                }
                set_last_playback_error(e);
            }
        }
    });
}

#[no_mangle]
pub extern "C" fn toggle_play_pause_handle(handle: u32) {
    let Some((_, controller)) = secondary_controller(handle) else {
        if handle == PRIMARY_HANDLE {
            toggle_play_pause();
        }
        return;
    };
    std::thread::spawn(move || {
        if let Ok(mut controller) = controller.lock() {
            if !controller.needs_reload() {
                controller.toggle_play_pause();
            } else if let Err(e) = controller.reload_stopped() {
                set_last_playback_error(e);
            }
        }
    });
}

#[no_mangle]
pub extern "C" fn get_playback_is_playing_handle(handle: u32) -> u32 {
    let Some((_, controller)) = secondary_controller(handle) else {
        return if handle == PRIMARY_HANDLE {
            get_playback_is_playing()
        } else {
            0
        };
    };
    media_logic::session::try_sample_or(controller, 0, |c| c.is_playing() as u32)
}

/// Per-handle `get_current_video_frame`, with the same try_lock-only contract: null while the
/// handle's controller is busy loading, never blocking the render loop.
#[no_mangle]
pub extern "C" fn get_current_video_frame_handle(handle: u32) -> *mut c_void {
    let Some((_, controller)) = secondary_controller(handle) else {
        return if handle == PRIMARY_HANDLE {
            get_current_video_frame()
        } else {
            std::ptr::null_mut()
        };
    };
    media_logic::session::try_sample_or(controller, std::ptr::null_mut(), |c| c.get_current_frame())
}

/// Per-handle `get_current_video_frame_with_crop` (same crop packing and try_lock contract).
#[no_mangle]
pub extern "C" fn get_current_video_frame_with_crop_handle(
    handle: u32,
    crop: *mut u64,
) -> *mut c_void {
    let Some((_, controller)) = secondary_controller(handle) else {
        return if handle == PRIMARY_HANDLE {
            get_current_video_frame_with_crop(crop)
        } else {
            std::ptr::null_mut()
        };
    };
    let Ok(controller) = controller.try_lock() else {
        return std::ptr::null_mut();
    };
    let (frame, packed) = controller.get_current_frame_with_crop();
    if !frame.is_null() && !crop.is_null() {
        unsafe {
            *crop = packed;
        }
    }
    frame
}

/// Per-handle `get_video_sample_aspect_ratio`; square pixels while the controller is busy.
#[no_mangle]
pub extern "C" fn get_video_sample_aspect_ratio_handle(handle: u32) -> u64 {
    let Some((_, controller)) = secondary_controller(handle) else {
        return if handle == PRIMARY_HANDLE {
            get_video_sample_aspect_ratio()
        } else {
            media_logic::sar::pack_sar(1, 1)
        };
    };
    media_logic::session::try_sample_or(controller, media_logic::sar::pack_sar(1, 1), |c| {
        let (num, den) = c.video_sar();
        media_logic::sar::pack_sar(num, den)
    })
}

/// Per-handle `get_video_is_hdr`: the transfer code `video.frag` tone-maps with (0 = SDR).
#[no_mangle]
pub extern "C" fn get_video_is_hdr_handle(handle: u32) -> u32 {
    let Some((index, controller)) = secondary_controller(handle) else {
        return if handle == PRIMARY_HANDLE {
            get_video_is_hdr()
        } else {
            0
        };
    };
    media_logic::session::try_sample_cached(controller, &LAST_SECONDARY_HDR[index], |c| {
        c.hdr_transfer().shader_code()
    })
}

/// Per-handle `get_video_progress`: leaves `current`/`total` untouched under contention.
#[no_mangle]
pub extern "C" fn get_video_progress_handle(handle: u32, current: *mut f32, total: *mut f32) {
    let Some((_, controller)) = secondary_controller(handle) else {
        if handle == PRIMARY_HANDLE {
            get_video_progress(current, total);
        }
        return;
    };
    if let Ok(controller) = controller.try_lock() {
        let (c, t) = controller.get_progress();
        unsafe {
            if !current.is_null() {
                *current = c as f32;
            }
            if !total.is_null() {
                *total = t as f32;
            }
        }
    }
}

// Espelho lock-free: chamado todo frame pelo render loop (try_lock, nunca lock()); em
// contencao o controller so reaplica no proximo frame.
static VOLUME_BITS: AtomicU32 = AtomicU32::new(0x3F800000); // 1.0f32

#[no_mangle]
pub extern "C" fn set_video_volume(volume: f32) {
    VOLUME_BITS.store(volume.clamp(0.0, 1.0).to_bits(), Ordering::Relaxed);
    if let Ok(mut controller) = CONTROLLER.try_lock() {
        controller.set_volume(volume);
    }
}

#[no_mangle]
pub extern "C" fn get_video_volume() -> f32 {
    f32::from_bits(VOLUME_BITS.load(Ordering::Relaxed))
}

#[no_mangle]
pub extern "C" fn set_playback_speed(speed: f32) {
    let speed = speed.clamp(0.25, 4.0);
    PLAYBACK_SPEED_BITS.store(speed.to_bits(), Ordering::Relaxed);
    if let Ok(mut controller) = CONTROLLER.try_lock() {
        controller.set_speed(speed);
    }
}

#[no_mangle]
pub extern "C" fn get_playback_speed() -> f32 {
    let fallback = f32::from_bits(PLAYBACK_SPEED_BITS.load(Ordering::Relaxed));
    media_logic::session::try_sample_or(&CONTROLLER, fallback, |controller| controller.get_speed())
}

#[no_mangle]
pub extern "C" fn cycle_audio_track() {
    spawn_loading(move || {
        if let Ok(mut controller) = CONTROLLER.lock() {
            controller.cycle_audio_track();
        }
    });
}

#[no_mangle]
pub extern "C" fn request_audio_reopen() {
    // Called from Android's AudioDeviceCallback on the main thread during VRActivity.onCreate()
    // (#306): never block on CONTROLLER.lock() if a background load/seek currently holds it.
    if let Ok(controller) = CONTROLLER.try_lock() {
        controller.request_audio_reopen();
    } else {
        std::thread::spawn(|| {
            if let Ok(controller) = CONTROLLER.lock() {
                controller.request_audio_reopen();
            }
        });
    }
}

#[no_mangle]
pub extern "C" fn get_audio_track_count() -> u32 {
    // try_sample_or: chamada periodica do render loop (C++ HUD / telemetry a 90Hz).
    // Se o lock estiver ocupado (load_at em background), devolve 0 sem bloquear a render thread.
    media_logic::session::try_sample_or(&CONTROLLER, 0, |controller| {
        controller.audio_track_count() as u32
    })
}

#[no_mangle]
pub extern "C" fn get_audio_track_index() -> u32 {
    // try_sample_or: chamada periodica do render loop (C++ HUD / telemetry a 90Hz).
    // Se o lock estiver ocupado (load_at em background), devolve 0 sem bloquear a render thread.
    media_logic::session::try_sample_or(&CONTROLLER, 0, |controller| {
        controller.audio_track_index() as u32
    })
}

/// Seleciona a trilha de audio desejada pro PROXIMO `load_at()` — nao troca
/// a trilha ao vivo (ver `PlaybackController::select_audio_track`). Uso
/// pretendido: a tela de detalhe do arquivo chama isto antes de tocar.
/// `desired_audio_track` e estado GLOBAL do controller — o chamador DEVE
/// chamar isto sempre antes de tocar (inclusive `ordinal = 0`), senao a
/// escolha feita num arquivo vaza silenciosamente pro proximo.
#[no_mangle]
pub extern "C" fn set_desired_audio_track(ordinal: u32) {
    DESIRED_AUDIO_TRACK.store(ordinal, Ordering::Relaxed);
    if let Ok(mut controller) = CONTROLLER.try_lock() {
        controller.select_audio_track(ordinal as usize);
    }
}

/// Atualiza a orientação da cabeça (quaternion x, y, z, w) a cada frame do OpenXR (~90Hz).
/// Lock-free, chamado diretamente pelo render loop C++.
#[no_mangle]
pub extern "C" fn set_head_pose_orientation(x: f32, y: f32, z: f32, w: f32) {
    media_logic::spatial_audio::set_global_head_orientation(x, y, z, w);
}

/// Configura o modo de processamento espacial:
/// 0 = DirectStereo (pass-through), 1 = VirtualizedBinaural (HRTF 3D), 2 = SimpleDownmix.
#[no_mangle]
pub extern "C" fn set_spatial_audio_mode(mode: u32) {
    media_logic::spatial_audio::set_global_spatial_mode(
        media_logic::spatial_audio::SpatialAudioMode::from(mode),
    );
}

#[no_mangle]
pub extern "C" fn get_spatial_audio_mode() -> u32 {
    media_logic::spatial_audio::get_global_spatial_mode() as u32
}

/// Ativa ou desativa rastreamento de cabeça (head tracking) no áudio espacial.
#[no_mangle]
pub extern "C" fn set_spatial_audio_head_tracking(enabled: u32) {
    media_logic::spatial_audio::set_global_head_tracking_enabled(enabled != 0);
}

#[no_mangle]
pub extern "C" fn get_spatial_audio_head_tracking() -> u32 {
    media_logic::spatial_audio::get_global_head_tracking_enabled() as u32
}

/// Ativa ou desativa o modo screen-locked para áudio espacial.
///
/// `locked = 1`: speakers ficam fixos relativos à tela (correto para conteúdo 2D).
/// `locked = 0`: speakers ficam no espaço absoluto / world-locked (padrão).
#[no_mangle]
pub extern "C" fn set_audio_screen_locked(locked: u32) {
    media_logic::spatial_audio::set_global_audio_screen_locked(locked != 0);
}

#[no_mangle]
pub extern "C" fn get_audio_screen_locked() -> u32 {
    media_logic::spatial_audio::get_global_audio_screen_locked() as u32
}

/// Atualiza a orientação do painel de vídeo 3D (quad) — usada no cálculo screen-locked.
/// Deve ser chamada pelo render loop sempre que a pose do quad for atualizada.
#[no_mangle]
pub extern "C" fn set_screen_orientation(x: f32, y: f32, z: f32, w: f32) {
    media_logic::spatial_audio::set_global_screen_orientation(x, y, z, w);
}

/// Frees the buffer returned by `thumbnail_session_decode`. `len` must match `out_len`.
#[no_mangle]
pub extern "C" fn free_rust_thumbnail_buffer(ptr: *mut u8, len: usize) {
    if ptr.is_null() {
        return;
    }
    unsafe {
        drop(Vec::from_raw_parts(ptr, len, len));
    }
}

/// Converts `ThumbnailImage` into a raw RGBA pointer and out-params (null on failure).
fn write_thumbnail(
    image: Option<core::thumbnail::ThumbnailImage>,
    out_width: *mut u32,
    out_height: *mut u32,
    out_len: *mut usize,
) -> *mut u8 {
    let (ptr, width, height, len) = match image {
        Some(img) => {
            let mut buf = img.rgba;
            buf.shrink_to_fit();
            let len = buf.len();
            let ptr = buf.as_mut_ptr();
            std::mem::forget(buf);
            (ptr, img.width, img.height, len)
        }
        None => (std::ptr::null_mut(), 0, 0, 0),
    };
    unsafe {
        if !out_width.is_null() {
            *out_width = width;
        }
        if !out_height.is_null() {
            *out_height = height;
        }
        if !out_len.is_null() {
            *out_len = len;
        }
    }
    ptr
}

/// Opens a video on an SMB share once and returns a session handle (0 on failure). The same
/// session yields the metadata (`thumbnail_session_metadata`) and the frame
/// (`thumbnail_session_decode`); always release it with `thumbnail_session_close`. BLOCKING
/// (network + container probe), so Kotlin must call it from `Dispatchers.IO`.
#[no_mangle]
pub extern "C" fn smb_thumbnail_open(
    host: *const std::os::raw::c_char,
    port: i32,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    domain: *const std::os::raw::c_char,
    share: *const std::os::raw::c_char,
    path: *const std::os::raw::c_char,
    cancel_token: u64,
) -> u64 {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return 0,
        };
        let share = match cstr_to_string(share) {
            Some(s) => s,
            None => return 0,
        };
        let path = match cstr_to_string(path) {
            Some(s) => s,
            None => return 0,
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        let domain = cstr_to_string(domain).unwrap_or_default();
        protocols::smb::SmbTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            share,
            path,
            username,
            password,
            domain,
        }
    };
    let internal_uri = target.to_internal();
    core::thumbnail::open_session(&internal_uri, cancel_token).unwrap_or(0)
}

/// Same as `smb_thumbnail_open`, for a file on an FTP server.
#[no_mangle]
pub extern "C" fn ftp_thumbnail_open(
    host: *const std::os::raw::c_char,
    port: i32,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    path: *const std::os::raw::c_char,
    cancel_token: u64,
) -> u64 {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return 0,
        };
        let path = match cstr_to_string(path) {
            Some(s) => s,
            None => return 0,
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        protocols::ftp::FtpTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            path,
            username,
            password,
        }
    };
    let internal_uri = target.to_internal();
    core::thumbnail::open_session(&internal_uri, cancel_token).unwrap_or(0)
}

/// Same as `smb_thumbnail_open`, for an SFTP server. `private_key` is the PEM content (not a
/// path, like `start_sftp_playback`); null or empty selects password authentication.
#[no_mangle]
pub extern "C" fn sftp_thumbnail_open(
    host: *const std::os::raw::c_char,
    port: i32,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    private_key: *const std::os::raw::c_char,
    expected_fingerprint: *const std::os::raw::c_char,
    path: *const std::os::raw::c_char,
    cancel_token: u64,
) -> u64 {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return 0,
        };
        let path = match cstr_to_string(path) {
            Some(s) => s,
            None => return 0,
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        let private_key = cstr_to_string(private_key).filter(|s| !s.is_empty());
        let expected_fingerprint = cstr_to_string(expected_fingerprint).filter(|s| !s.is_empty());
        protocols::sftp::SftpTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            path,
            username,
            password,
            private_key,
            expected_fingerprint,
        }
    };
    if target.validate().is_err() {
        return 0;
    }
    let internal_uri = target.to_internal();
    core::thumbnail::open_session(&internal_uri, cancel_token).unwrap_or(0)
}

/// Same as `smb_thumbnail_open`, for a file on an NFS server.
#[no_mangle]
pub extern "C" fn nfs_thumbnail_open(
    host: *const std::os::raw::c_char,
    port: i32,
    export_path: *const std::os::raw::c_char,
    file_path: *const std::os::raw::c_char,
    version: i32,
    cancel_token: u64,
) -> u64 {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return 0,
        };
        let export_path = match cstr_to_string(export_path) {
            Some(s) => s,
            None => return 0,
        };
        let file_path = match cstr_to_string(file_path) {
            Some(s) => s,
            None => return 0,
        };
        protocols::nfs::NfsTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            export_path,
            file_path,
            version: version.clamp(3, 4) as u8,
        }
    };
    let internal_uri = target.to_internal();
    core::thumbnail::open_session(&internal_uri, cancel_token).unwrap_or(0)
}

/// Same as `smb_thumbnail_open`, for a file on a WebDAV server.
#[no_mangle]
pub extern "C" fn webdav_thumbnail_open(
    host: *const std::os::raw::c_char,
    port: i32,
    base_path: *const std::os::raw::c_char,
    file_path: *const std::os::raw::c_char,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    use_https: i32,
    accept_invalid_certs: i32,
    cancel_token: u64,
) -> u64 {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return 0,
        };
        let base_path = match cstr_to_string(base_path) {
            Some(s) => s,
            None => return 0,
        };
        let file_path = match cstr_to_string(file_path) {
            Some(s) => s,
            None => return 0,
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        protocols::webdav::WebdavTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            base_path,
            file_path,
            username,
            password,
            use_https: use_https != 0,
            accept_invalid_certs: accept_invalid_certs != 0,
        }
    };
    let internal_uri = target.to_internal();
    core::thumbnail::open_session(&internal_uri, cancel_token).unwrap_or(0)
}

/// Cancela a geração de um thumbnail de listagem em andamento identificada por `cancel_token`.
#[no_mangle]
pub extern "C" fn cancel_thumbnail_generation(cancel_token: u64) {
    core::thumbnail::cancel_thumbnail_generation(cancel_token);
}

/// Metadata wire string (`media_logic::metadata_wire`) of an open thumbnail session, or null for an
/// unknown handle. Free with `free_rust_string`.
#[no_mangle]
pub extern "C" fn thumbnail_session_metadata(handle: u64) -> *mut std::os::raw::c_char {
    match core::thumbnail::session_metadata_wire(handle) {
        Some(wire) => string_to_c_char(wire),
        None => std::ptr::null_mut(),
    }
}

/// Decodes one RGBA frame (`max_width * max_height * 4` bytes) from an open session. The session stays
/// open (its metadata may now carry a visually detected stereo layout) until `thumbnail_session_close`.
/// BLOCKING. Null on any failure; free the buffer with `free_rust_thumbnail_buffer`.
#[no_mangle]
pub extern "C" fn thumbnail_session_decode(
    handle: u64,
    max_width: u32,
    max_height: u32,
    out_width: *mut u32,
    out_height: *mut u32,
    out_len: *mut usize,
) -> *mut u8 {
    let image = core::thumbnail::decode_session(handle, max_width, max_height);
    write_thumbnail(image, out_width, out_height, out_len)
}

/// Releases a thumbnail session; safe to call after `thumbnail_session_decode` or twice.
#[no_mangle]
pub extern "C" fn thumbnail_session_close(handle: u64) {
    core::thumbnail::close_session(handle);
}

/// Libera o buffer retornado por `smb_generate_thumbnail_strip`/
/// `sftp_generate_thumbnail_strip`. Mesma ressalva de
/// `free_rust_thumbnail_buffer`: `len` precisa ser exatamente o `out_len`
/// devolvido por essas chamadas.
#[no_mangle]
pub extern "C" fn free_rust_thumbnail_strip(ptr: *mut u8, len: usize) {
    if ptr.is_null() {
        return;
    }
    unsafe {
        drop(Vec::from_raw_parts(ptr, len, len));
    }
}

/// Como `write_thumbnail`, mas pra `core::thumbnail::ThumbnailStrip` —
/// `out_count` e o numero de frames concatenados no buffer (a posicao do
/// frame `i` e sempre `(i+1) * interval_secs`, o Kotlin ja sabe
/// `interval_secs` porque foi ele quem pediu).
fn write_thumbnail_strip(
    strip: Option<core::thumbnail::ThumbnailStrip>,
    out_width: *mut u32,
    out_height: *mut u32,
    out_count: *mut usize,
    out_len: *mut usize,
) -> *mut u8 {
    let (ptr, width, height, count, len) = match strip {
        Some(s) => {
            let mut buf = s.rgba;
            buf.shrink_to_fit();
            let len = buf.len();
            let ptr = buf.as_mut_ptr();
            std::mem::forget(buf);
            (ptr, s.width, s.height, s.count, len)
        }
        None => (std::ptr::null_mut(), 0, 0, 0, 0),
    };
    unsafe {
        if !out_width.is_null() {
            *out_width = width;
        }
        if !out_height.is_null() {
            *out_height = height;
        }
        if !out_count.is_null() {
            *out_count = count;
        }
        if !out_len.is_null() {
            *out_len = len;
        }
    }
    ptr
}

/// Generates a thumbnail strip for seekbar preview from an SMB share (see `core::thumbnail::generate_strip`).
/// Same blocking constraints as `smb_thumbnail_open` (call from Dispatchers.IO); free with `free_rust_thumbnail_strip`.
#[no_mangle]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn smb_generate_thumbnail_strip(
    host: *const std::os::raw::c_char,
    port: i32,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    domain: *const std::os::raw::c_char,
    share: *const std::os::raw::c_char,
    path: *const std::os::raw::c_char,
    interval_secs: f32,
    max_width: u32,
    max_height: u32,
    out_width: *mut u32,
    out_height: *mut u32,
    out_count: *mut usize,
    out_len: *mut usize,
) -> *mut u8 {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return write_thumbnail_strip(None, out_width, out_height, out_count, out_len),
        };
        let share = match cstr_to_string(share) {
            Some(s) => s,
            None => return write_thumbnail_strip(None, out_width, out_height, out_count, out_len),
        };
        let path = match cstr_to_string(path) {
            Some(s) => s,
            None => return write_thumbnail_strip(None, out_width, out_height, out_count, out_len),
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        let domain = cstr_to_string(domain).unwrap_or_default();
        protocols::smb::SmbTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            share,
            path,
            username,
            password,
            domain,
        }
    };
    // Experimento (docs/SEEK-NETWORK-STUTTER-NEXT-SESSION.md): antes, `playback_is_active()`
    // recusava a tira inteira se o playback estivesse ativo (duas sessoes MediaCodec
    // concorrentes derrubavam o driver de video). Agora serializa so a JANELA de
    // setup (new+configure+start) via HwDecoder::new_configured_and_started
    // (SESSION_SETUP_LOCK em core/src/decoder.rs), deixando o resto da decodificacao
    // rodar concorrente com o playback principal — precisa validar em hardware real
    // que isso de fato evita o crash antigo antes de considerar definitivo.
    let internal_uri = target.to_internal();
    let strip =
        core::thumbnail::generate_strip(&internal_uri, interval_secs as f64, max_width, max_height);
    write_thumbnail_strip(strip, out_width, out_height, out_count, out_len)
}

/// Generates a thumbnail strip for seekbar preview from an SFTP server.
/// `private_key` is the PEM content (matching `sftp_thumbnail_open`).
#[no_mangle]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn sftp_generate_thumbnail_strip(
    host: *const std::os::raw::c_char,
    port: i32,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    private_key: *const std::os::raw::c_char,
    expected_fingerprint: *const std::os::raw::c_char,
    path: *const std::os::raw::c_char,
    interval_secs: f32,
    max_width: u32,
    max_height: u32,
    out_width: *mut u32,
    out_height: *mut u32,
    out_count: *mut usize,
    out_len: *mut usize,
) -> *mut u8 {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return write_thumbnail_strip(None, out_width, out_height, out_count, out_len),
        };
        let path = match cstr_to_string(path) {
            Some(s) => s,
            None => return write_thumbnail_strip(None, out_width, out_height, out_count, out_len),
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        let private_key = cstr_to_string(private_key).filter(|s| !s.is_empty());
        let expected_fingerprint = cstr_to_string(expected_fingerprint).filter(|s| !s.is_empty());
        protocols::sftp::SftpTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            path,
            username,
            password,
            private_key,
            expected_fingerprint,
        }
    };
    if target.validate().is_err() {
        return write_thumbnail_strip(None, out_width, out_height, out_count, out_len);
    }
    // Ver comentario equivalente em smb_generate_thumbnail_strip acima — experimento,
    // playback_is_active() nao gate mais aqui, SESSION_SETUP_LOCK assume esse papel.
    let internal_uri = target.to_internal();
    let strip =
        core::thumbnail::generate_strip(&internal_uri, interval_secs as f64, max_width, max_height);
    write_thumbnail_strip(strip, out_width, out_height, out_count, out_len)
}

/// Interrompe uma geracao de tira de scrub em andamento (`sftp_generate_thumbnail_strip`/
/// `smb_generate_thumbnail_strip`) — essas chamadas sao sincronas/bloqueantes
/// e um Job.cancel() do lado Kotlin nao as interrompe (ver
/// docs/SEEK-NETWORK-STUTTER-NEXT-SESSION.md). Chamar quando o arrasto do
/// tracker termina (`stopScrubPreview`), pra nao deixar uma geracao orfa
/// competindo por banda/decoder com o playback principal.
#[no_mangle]
pub extern "C" fn cancel_thumbnail_strip_generation() {
    core::thumbnail::cancel_strip_generation();
}

/// Runs `core::metadata::extract` and serializes the result into a wire string
/// (freed with `free_rust_string`), or `"ERROR:<CODE>:<msg>"` on failure. Reused across
/// local and network metadata functions.
fn metadata_to_c_char(internal_uri: &str) -> *mut std::os::raw::c_char {
    match core::metadata::extract(internal_uri) {
        Ok(meta) => string_to_c_char(media_logic::metadata_wire::encode(&meta)),
        Err(e) => error_to_c_char(e),
    }
}

/// T13.1: extrai metadados de midia (container, duracao, bitrate, trilhas)
/// de um arquivo local ou de uma URL http(s):// direta — `core::metadata::extract`
/// despacha por esquema do mesmo jeito que o playback, entao uma unica funcao
/// cobre os dois casos. Chamada BLOQUEANTE (probe de container, sem decodificar
/// frame nenhum) — Kotlin SEMPRE de `Dispatchers.IO`. Retorno DEVE ser
/// liberado com `free_rust_string`.
#[no_mangle]
pub extern "C" fn read_media_metadata(
    path: *const std::os::raw::c_char,
) -> *mut std::os::raw::c_char {
    let path = match unsafe { cstr_to_string(path) } {
        Some(s) => s,
        None => return error_to_c_char("caminho invalido"),
    };
    metadata_to_c_char(&path)
}

/// Reads media metadata from an SMB share.
#[no_mangle]
pub extern "C" fn smb_read_metadata(
    host: *const std::os::raw::c_char,
    port: i32,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    domain: *const std::os::raw::c_char,
    share: *const std::os::raw::c_char,
    path: *const std::os::raw::c_char,
) -> *mut std::os::raw::c_char {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return error_to_c_char("host invalido"),
        };
        let share = match cstr_to_string(share) {
            Some(s) => s,
            None => return error_to_c_char("share invalido"),
        };
        let path = match cstr_to_string(path) {
            Some(s) => s,
            None => return error_to_c_char("caminho invalido"),
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        let domain = cstr_to_string(domain).unwrap_or_default();
        protocols::smb::SmbTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            share,
            path,
            username,
            password,
            domain,
        }
    };
    metadata_to_c_char(&target.to_internal())
}

/// Mesma logica de `read_media_metadata`, para um arquivo num servidor FTP.
#[no_mangle]
pub extern "C" fn ftp_read_metadata(
    host: *const std::os::raw::c_char,
    port: i32,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    path: *const std::os::raw::c_char,
) -> *mut std::os::raw::c_char {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return error_to_c_char("host invalido"),
        };
        let path = match cstr_to_string(path) {
            Some(s) => s,
            None => return error_to_c_char("caminho invalido"),
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        protocols::ftp::FtpTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            path,
            username,
            password,
        }
    };
    metadata_to_c_char(&target.to_internal())
}

/// Reads media metadata from an SFTP server.
/// `private_key` is the PEM content (matching `sftp_thumbnail_open`).
#[no_mangle]
pub extern "C" fn sftp_read_metadata(
    host: *const std::os::raw::c_char,
    port: i32,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    private_key: *const std::os::raw::c_char,
    expected_fingerprint: *const std::os::raw::c_char,
    path: *const std::os::raw::c_char,
) -> *mut std::os::raw::c_char {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return error_to_c_char("host invalido"),
        };
        let path = match cstr_to_string(path) {
            Some(s) => s,
            None => return error_to_c_char("caminho invalido"),
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        let private_key = cstr_to_string(private_key).filter(|s| !s.is_empty());
        let expected_fingerprint = cstr_to_string(expected_fingerprint).filter(|s| !s.is_empty());
        protocols::sftp::SftpTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            path,
            username,
            password,
            private_key,
            expected_fingerprint,
        }
    };
    if target.validate().is_err() {
        return error_to_c_char("credenciais SFTP invalidas");
    }
    metadata_to_c_char(&target.to_internal())
}

/// Same as `read_media_metadata`, for a file on an NFS server.
#[no_mangle]
pub extern "C" fn nfs_read_metadata(
    host: *const std::os::raw::c_char,
    port: i32,
    export_path: *const std::os::raw::c_char,
    file_path: *const std::os::raw::c_char,
    version: i32,
) -> *mut std::os::raw::c_char {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return error_to_c_char("host invalido"),
        };
        let export_path = match cstr_to_string(export_path) {
            Some(s) => s,
            None => return error_to_c_char("export invalido"),
        };
        let file_path = match cstr_to_string(file_path) {
            Some(s) => s,
            None => return error_to_c_char("caminho invalido"),
        };
        protocols::nfs::NfsTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            export_path,
            file_path,
            version: version.clamp(3, 4) as u8,
        }
    };
    metadata_to_c_char(&target.to_internal())
}

/// Same as `read_media_metadata`, for a file on a WebDAV server.
#[no_mangle]
pub extern "C" fn webdav_read_metadata(
    host: *const std::os::raw::c_char,
    port: i32,
    base_path: *const std::os::raw::c_char,
    file_path: *const std::os::raw::c_char,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    use_https: i32,
    accept_invalid_certs: i32,
) -> *mut std::os::raw::c_char {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return error_to_c_char("host invalido"),
        };
        let base_path = match cstr_to_string(base_path) {
            Some(s) => s,
            None => return error_to_c_char("base_path invalido"),
        };
        let file_path = match cstr_to_string(file_path) {
            Some(s) => s,
            None => return error_to_c_char("caminho invalido"),
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        protocols::webdav::WebdavTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            base_path,
            file_path,
            username,
            password,
            use_https: use_https != 0,
            accept_invalid_certs: accept_invalid_certs != 0,
        }
    };
    metadata_to_c_char(&target.to_internal())
}

#[no_mangle]
pub extern "C" fn get_video_progress(current: *mut f32, total: *mut f32) {
    // try_lock — mesmo motivo de get_current_video_frame() acima (chamada
    // periodica automatica do render loop, ~10Hz, nao uma acao explicita do
    // usuario). Se o lock estiver ocupado (load() em andamento), so deixa
    // current/total como estavam (o C++ ja cacheia o ultimo valor lido) em
    // vez de bloquear a thread de render.
    if let Ok(controller) = CONTROLLER.try_lock() {
        let (c, t) = controller.get_progress();
        unsafe {
            if !current.is_null() {
                *current = c as f32;
            }
            if !total.is_null() {
                *total = t as f32;
            }
        }
    }
}

// ============================================================================
// Legendas (SRT / WebVTT — Fase 0.2 T9.1-T9.6)
// ============================================================================

#[no_mangle]
pub extern "C" fn set_subtitle_track(track_index: i32) {
    if let Ok(mut controller) = CONTROLLER.try_lock() {
        controller.set_subtitle_track(track_index);
    } else {
        std::thread::spawn(move || {
            if let Ok(mut controller) = CONTROLLER.lock() {
                controller.set_subtitle_track(track_index);
            }
        });
    }
}

#[no_mangle]
pub extern "C" fn get_subtitle_track() -> i32 {
    if let Ok(controller) = CONTROLLER.try_lock() {
        controller.get_subtitle_track()
    } else {
        -1
    }
}

#[no_mangle]
pub extern "C" fn set_subtitle_offset_ms(offset_ms: i64) {
    SUBTITLE_OFFSET_MS.store(offset_ms, Ordering::Relaxed);
    if let Ok(mut controller) = CONTROLLER.try_lock() {
        controller.set_subtitle_offset_ms(offset_ms);
    }
}

#[no_mangle]
pub extern "C" fn get_subtitle_offset_ms() -> i64 {
    if let Ok(controller) = CONTROLLER.try_lock() {
        controller.get_subtitle_offset_ms()
    } else {
        SUBTITLE_OFFSET_MS.load(Ordering::Relaxed)
    }
}

#[no_mangle]
pub extern "C" fn load_external_subtitle(path: *const std::os::raw::c_char) -> u32 {
    let path_str = match unsafe { cstr_to_string(path) } {
        Some(s) => s,
        None => return 0,
    };
    if let Ok(mut controller) = CONTROLLER.try_lock() {
        controller.load_external_subtitle(&path_str).unwrap_or(0)
    } else {
        0
    }
}

/// Define o idioma do sistema (ex.: `"pt-BR"`) para a auto-seleção de faixa de
/// legenda embutida — T7.6. Deve ser chamado antes de `load_video_playback`
/// para ter efeito no arquivo carregado a seguir.
/// Totalmente lock-free em relação ao CONTROLLER para nunca travar a thread de UI do Android.
#[no_mangle]
pub extern "C" fn set_preferred_subtitle_language(lang: *const std::os::raw::c_char) {
    let lang_str = unsafe { cstr_to_string(lang) }.unwrap_or_default();
    let trimmed = lang_str.trim().to_string();
    if let Ok(mut pref) = PREFERRED_SUBTITLE_LANGUAGE.write() {
        *pref = if trimmed.is_empty() {
            None
        } else {
            Some(trimmed.clone())
        };
    }
    if let Ok(mut controller) = CONTROLLER.try_lock() {
        controller.set_preferred_subtitle_language(&trimmed);
    }
}

#[no_mangle]
pub extern "C" fn get_subtitle_track_count() -> u32 {
    if let Ok(controller) = CONTROLLER.try_lock() {
        controller.get_subtitle_track_count() as u32
    } else {
        0
    }
}

#[no_mangle]
pub extern "C" fn get_subtitle_track_info_wire() -> *mut std::os::raw::c_char {
    if let Ok(controller) = CONTROLLER.try_lock() {
        let count = controller.get_subtitle_track_count();
        let mut lines = Vec::with_capacity(count);
        for i in 0..count {
            if let Some(info) = controller.get_subtitle_track_info(i) {
                lines.push(format!(
                    "{}\t{}\t{}",
                    info.language.replace(['\t', '\n'], " "),
                    info.title.replace(['\t', '\n'], " "),
                    if info.is_external { 1 } else { 0 }
                ));
            }
        }
        string_to_c_char(lines.join("\n"))
    } else {
        string_to_c_char(String::new())
    }
}

#[no_mangle]
pub extern "C" fn get_audio_track_info_wire() -> *mut std::os::raw::c_char {
    if let Ok(controller) = CONTROLLER.try_lock() {
        let wire = media_logic::track_info::format_audio_track_info_wire(
            controller.get_available_audio_tracks(),
        );
        string_to_c_char(wire)
    } else {
        string_to_c_char(String::new())
    }
}

#[no_mangle]
pub extern "C" fn get_active_subtitle_text(
    out_buf: *mut std::os::raw::c_char,
    max_len: usize,
) -> u32 {
    if out_buf.is_null() || max_len == 0 {
        return 0;
    }
    if let Ok(controller) = CONTROLLER.try_lock() {
        if let Some(text) = controller.get_active_subtitle_text() {
            let bytes = text.as_bytes();
            let copy_len = bytes.len().min(max_len - 1);
            unsafe {
                std::ptr::copy_nonoverlapping(bytes.as_ptr(), out_buf as *mut u8, copy_len);
                *out_buf.add(copy_len) = 0;
            }
            return copy_len as u32;
        }
    }
    unsafe {
        *out_buf = 0;
    }
    0
}

// ============================================================================
// Legendas Avançadas ASS/SSA e PGS (Fase 0.3 Seção 7)
// ============================================================================

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct PgsSubtitleInfo {
    pub x: u16,
    pub y: u16,
    pub width: u16,
    pub height: u16,
    pub screen_width: u16,
    pub screen_height: u16,
    pub start_ms: u64,
    pub end_ms: u64,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct AssSpanFfi {
    pub char_offset: u32,
    pub char_length: u32,
    pub r: u8,
    pub g: u8,
    pub b: u8,
    pub a: u8,
    pub bold: u8,
    pub italic: u8,
    pub _reserved: u16,
    pub font_size: f32,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct AssSubtitleInfo {
    pub alignment: u32,
    pub has_pos: u32,
    pub pos_x: f32,
    pub pos_y: f32,
    pub play_res_x: f32,
    pub play_res_y: f32,
    pub start_ms: u64,
    pub end_ms: u64,
    pub span_count: u32,
}

#[no_mangle]
pub extern "C" fn has_active_pgs() -> bool {
    if let Ok(controller) = CONTROLLER.try_lock() {
        controller.with_active_pgs(|_| ()).is_some()
    } else {
        false
    }
}

#[no_mangle]
pub extern "C" fn get_active_pgs_info(
    out_x: *mut u16,
    out_y: *mut u16,
    out_width: *mut u16,
    out_height: *mut u16,
    out_screen_w: *mut u16,
    out_screen_h: *mut u16,
) -> bool {
    if let Ok(controller) = CONTROLLER.try_lock() {
        return controller
            .with_active_pgs(|pgs| unsafe {
                if !out_x.is_null() {
                    *out_x = pgs.x;
                }
                if !out_y.is_null() {
                    *out_y = pgs.y;
                }
                if !out_width.is_null() {
                    *out_width = pgs.width;
                }
                if !out_height.is_null() {
                    *out_height = pgs.height;
                }
                if !out_screen_w.is_null() {
                    *out_screen_w = pgs.screen_width;
                }
                if !out_screen_h.is_null() {
                    *out_screen_h = pgs.screen_height;
                }
            })
            .is_some();
    }
    false
}

#[no_mangle]
pub extern "C" fn get_active_pgs_id() -> u64 {
    if let Ok(controller) = CONTROLLER.try_lock() {
        if let Some(id) = controller.with_active_pgs(|pgs| pgs.start_ms) {
            return id;
        }
    }
    0
}

#[no_mangle]
pub extern "C" fn copy_active_pgs_rgba(out_buf: *mut u8, max_len: usize) -> u32 {
    if out_buf.is_null() || max_len == 0 {
        return 0;
    }
    if let Ok(controller) = CONTROLLER.try_lock() {
        if let Some(copy_len) = controller.with_active_pgs(|pgs| {
            let copy_len = pgs.rgba.len().min(max_len);
            unsafe {
                std::ptr::copy_nonoverlapping(pgs.rgba.as_ptr(), out_buf, copy_len);
            }
            copy_len as u32
        }) {
            return copy_len;
        }
    }
    0
}

#[no_mangle]
pub extern "C" fn has_active_ass() -> bool {
    if let Ok(controller) = CONTROLLER.try_lock() {
        controller.with_active_ass_event(|_, _| ()).is_some()
    } else {
        false
    }
}

#[no_mangle]
pub extern "C" fn get_active_ass_info(
    out_info: *mut AssSubtitleInfo,
    out_text: *mut std::os::raw::c_char,
    max_text_len: usize,
    out_spans: *mut AssSpanFfi,
    max_spans: usize,
) -> bool {
    if let Ok(controller) = CONTROLLER.try_lock() {
        return controller
            .with_active_ass_event(|event, script_info| {
                if !out_info.is_null() {
                    let info = AssSubtitleInfo {
                        alignment: event.alignment as u32,
                        has_pos: if event.pos.is_some() { 1 } else { 0 },
                        pos_x: event.pos.map(|p| p.0).unwrap_or(0.0),
                        pos_y: event.pos.map(|p| p.1).unwrap_or(0.0),
                        play_res_x: script_info.play_res_x as f32,
                        play_res_y: script_info.play_res_y as f32,
                        start_ms: event.start_ms,
                        end_ms: event.end_ms,
                        span_count: event.spans.len().min(max_spans) as u32,
                    };
                    unsafe {
                        *out_info = info;
                    }
                }

                if !out_text.is_null() && max_text_len > 0 {
                    let bytes = event.text.as_bytes();
                    let copy_len = bytes.len().min(max_text_len - 1);
                    unsafe {
                        std::ptr::copy_nonoverlapping(
                            bytes.as_ptr(),
                            out_text as *mut u8,
                            copy_len,
                        );
                        *out_text.add(copy_len) = 0;
                    }
                }

                if !out_spans.is_null() && max_spans > 0 {
                    let count = event.spans.len().min(max_spans);
                    let mut current_offset: u32 = 0;
                    for i in 0..count {
                        let span = &event.spans[i];
                        let span_len = span.text.len() as u32;
                        let ffi_span = AssSpanFfi {
                            char_offset: current_offset,
                            char_length: span_len,
                            r: span.colour.r,
                            g: span.colour.g,
                            b: span.colour.b,
                            a: span.colour.a,
                            bold: if span.bold { 1 } else { 0 },
                            italic: if span.italic { 1 } else { 0 },
                            _reserved: 0,
                            font_size: span.font_size,
                        };
                        unsafe {
                            *out_spans.add(i) = ffi_span;
                        }
                        current_offset += span_len;
                    }
                }
            })
            .is_some();
    }
    false
}

// =============================================================================
// Download Offline (Fase 0.4 Seção 4 / T4.1-T4.3)
// =============================================================================

#[no_mangle]
pub extern "C" fn download_enqueue(
    id: *const std::os::raw::c_char,
    source_uri: *const std::os::raw::c_char,
    destination_path: *const std::os::raw::c_char,
) -> i32 {
    let id_str = match unsafe { cstr_to_string(id) } {
        Some(s) => s,
        None => return -1,
    };
    let uri_str = match unsafe { cstr_to_string(source_uri) } {
        Some(s) => s,
        None => return -1,
    };
    let dest_str = match unsafe { cstr_to_string(destination_path) } {
        Some(s) => s,
        None => return -1,
    };

    match DOWNLOAD_MANAGER.enqueue(&id_str, &uri_str, &dest_str) {
        Ok(()) => 0,
        Err(e) => {
            unsafe {
                log(6, &format!("download_enqueue error: {e}"));
            }
            -2
        }
    }
}

#[no_mangle]
pub extern "C" fn download_pause(id: *const std::os::raw::c_char) -> i32 {
    let id_str = match unsafe { cstr_to_string(id) } {
        Some(s) => s,
        None => return -1,
    };
    if DOWNLOAD_MANAGER.pause(&id_str) {
        0
    } else {
        -1
    }
}

#[no_mangle]
pub extern "C" fn download_resume(id: *const std::os::raw::c_char) -> i32 {
    let id_str = match unsafe { cstr_to_string(id) } {
        Some(s) => s,
        None => return -1,
    };
    if DOWNLOAD_MANAGER.resume(&id_str) {
        0
    } else {
        -1
    }
}

#[no_mangle]
pub extern "C" fn download_cancel(id: *const std::os::raw::c_char) -> i32 {
    let id_str = match unsafe { cstr_to_string(id) } {
        Some(s) => s,
        None => return -1,
    };
    if DOWNLOAD_MANAGER.cancel(&id_str) {
        0
    } else {
        -1
    }
}

#[no_mangle]
pub extern "C" fn download_get_stats(
    id: *const std::os::raw::c_char,
    out_downloaded: *mut u64,
    out_total: *mut u64,
    out_speed_bps: *mut u64,
    out_state: *mut u32,
) -> i32 {
    let id_str = match unsafe { cstr_to_string(id) } {
        Some(s) => s,
        None => return -1,
    };
    let stats = match DOWNLOAD_MANAGER.get_stats(&id_str) {
        Some(s) => s,
        None => return -2,
    };

    unsafe {
        if !out_downloaded.is_null() {
            *out_downloaded = stats.downloaded_bytes;
        }
        if !out_total.is_null() {
            *out_total = stats.total_bytes;
        }
        if !out_speed_bps.is_null() {
            *out_speed_bps = stats.speed_bps;
        }
        if !out_state.is_null() {
            *out_state = stats.state as u32;
        }
    }
    0
}

#[no_mangle]
pub extern "C" fn download_set_playback_active(active: u32) {
    update_network_readers(|readers| readers.set_external(active != 0));
}

// ---------------------------------------------------------------------------
// 3D .cube Color LUT
// ---------------------------------------------------------------------------

struct ActiveLutState {
    size: u32,
    data: Vec<u8>,
}

static ACTIVE_LUT: Lazy<RwLock<Option<ActiveLutState>>> = Lazy::new(|| RwLock::new(None));
static LUT_GENERATION_COUNTER: AtomicU64 = AtomicU64::new(0);

#[no_mangle]
pub extern "C" fn load_video_lut_cube(data: *const u8, len: usize) -> i32 {
    if data.is_null() || len == 0 {
        return 0;
    }
    let slice = unsafe { std::slice::from_raw_parts(data, len) };
    match media_logic::lut::parse_cube_lut_bytes(slice) {
        Ok(lut) => {
            if let Ok(mut lock) = ACTIVE_LUT.write() {
                *lock = Some(ActiveLutState {
                    size: lut.size,
                    data: lut.data,
                });
                LUT_GENERATION_COUNTER.fetch_add(1, Ordering::SeqCst);
                1
            } else {
                0
            }
        }
        Err(e) => {
            log::warn!("load_video_lut_cube failed: {e}");
            0
        }
    }
}

#[no_mangle]
pub extern "C" fn clear_video_lut() {
    if let Ok(mut lock) = ACTIVE_LUT.write() {
        if lock.is_some() {
            *lock = None;
            LUT_GENERATION_COUNTER.fetch_add(1, Ordering::SeqCst);
        }
    }
}

#[no_mangle]
pub extern "C" fn get_video_lut_generation() -> u64 {
    LUT_GENERATION_COUNTER.load(Ordering::SeqCst)
}

#[no_mangle]
pub extern "C" fn copy_video_lut_rgba8(
    out_buf: *mut u8,
    capacity: usize,
    out_size: *mut u32,
) -> i32 {
    if out_size.is_null() {
        return -1;
    }
    if let Ok(lock) = ACTIVE_LUT.read() {
        match lock.as_ref() {
            Some(lut) => {
                unsafe {
                    *out_size = lut.size;
                }
                let needed = lut.data.len();
                if out_buf.is_null() {
                    return needed as i32;
                }
                if capacity < needed {
                    return -1;
                }
                unsafe {
                    std::ptr::copy_nonoverlapping(lut.data.as_ptr(), out_buf, needed);
                }
                needed as i32
            }
            None => {
                unsafe {
                    *out_size = 0;
                }
                0
            }
        }
    } else {
        -1
    }
}

// ---------------------------------------------------------------------------
// Network connection timeout configuration
// ---------------------------------------------------------------------------

/// Configures the global network connection/request timeout in seconds.
#[no_mangle]
pub extern "C" fn set_network_connect_timeout_secs(secs: u32) {
    protocols::set_connect_timeout_secs(secs as u64);
}

/// Returns the configured global network connection/request timeout in seconds.
#[no_mangle]
pub extern "C" fn get_network_connect_timeout_secs() -> u32 {
    protocols::get_connect_timeout_secs() as u32
}
