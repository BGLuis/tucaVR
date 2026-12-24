// Bridge Rust -> C++: API C ABI plana (extern "C"), consumida diretamente
// por native/src/vr_player_app.cpp. O Kotlin nunca chama este crate
// diretamente — ele so fala com o C++ via JNI (ver VRActivity.kt), que e
// quem precisa de acesso sincrono e de baixo overhead ao frame decodificado
// a cada frame do render loop OpenXR. Por isso um bridge Kotlin<->Rust via
// UniFFI (cogitado no ADR-002 original) nao se aplica aqui: nao ha nenhum
// caminho de chamada onde o Kotlin fale com o Rust sem passar pelo C++.
// Ver ADR-002 (revisado) em docs/REQUIREMENTS.md.

mod downloads;
mod lut;
mod network;
mod playback_control;
mod player_handles;
mod settings;
mod subtitles;
mod telemetry;
mod thumbnails;

use core::playback::PlaybackController;
use media_logic::download_pause::NetworkReaders;
use media_logic::player_handles::{slot_index, PlayerHandles, MAX_PLAYERS, PRIMARY_HANDLE};
use once_cell::sync::Lazy;
use std::sync::atomic::{AtomicBool, AtomicI64, AtomicU32, AtomicU64, Ordering};
use std::sync::{Arc, Mutex, RwLock};

pub use subtitles::{AssSpanFfi, AssSubtitleInfo, PgsSubtitleInfo};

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
    let Some(index) = slot_index(handle) else {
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
    let Some(index) = slot_index(handle) else {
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
    let index = slot_index(handle)?;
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

// Loads and seeks in progress. A count, not a bool, because two of them can overlap (e.g. the
// user releases the seekbar and drags it again before the first seek ends) and the first one to
// end must not clear the indicator of the other. The high 32 bits number the session, changed by
// reset_process_state: a load that outlives its session no longer counts, so it must not
// decrement the count of the next one. Never read under the CONTROLLER lock.
static LOADING_COUNT: AtomicU64 = AtomicU64::new(0);
const LOADING_SESSION_SHIFT: u32 = 32;

fn reset_loading_count() {
    let _ = LOADING_COUNT.try_update(Ordering::SeqCst, Ordering::SeqCst, |count| {
        Some((count >> LOADING_SESSION_SHIFT).wrapping_add(1) << LOADING_SESSION_SHIFT)
    });
}

/// Roda `f` numa thread separada com o contador de loading incrementado
/// durante a execucao — usado em todo ponto que faz stop()+load()/seek()
/// (reconexao de rede + reprobe do demuxer podem levar segundos, ver
/// docs/NETWORK-IO-PERFORMANCE.md). UI consome via get_playback_is_loading()
/// (polling, mesmo padrao de get_video_progress) para mostrar um indicador
/// de carregamento em vez de a tela simplesmente parar de responder.
fn spawn_loading<F: FnOnce() + Send + 'static>(f: F) {
    let session = LOADING_COUNT.fetch_add(1, Ordering::Relaxed) >> LOADING_SESSION_SHIFT;
    std::thread::spawn(move || {
        f();
        let _ = LOADING_COUNT.try_update(Ordering::Relaxed, Ordering::Relaxed, |count| {
            (count >> LOADING_SESSION_SHIFT == session).then(|| count - 1)
        });
    });
}

/// Debug/UI (docs/DEBUGGING.md): 1 enquanto ha pelo menos um load()/seek()
/// em andamento em background (ver spawn_loading acima), 0 caso contrario.
/// Nao toca o mutex de CONTROLLER — pode ser chamado a qualquer momento,
/// inclusive enquanto load()/seek() o segura, sem risco de bloquear.
#[no_mangle]
pub extern "C" fn get_playback_is_loading() -> u32 {
    (LOADING_COUNT.load(Ordering::Relaxed) as u32 > 0) as u32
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
    let _ = FEEDBACK_EVENT.try_update(Ordering::Relaxed, Ordering::Relaxed, |prev| {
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
// polling de estatica atomica usado por get_playback_feedback_event, acima).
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

/// Preferência do usuário para pausar automaticamente ao sair pro menu do sistema / passthrough.
/// Ativada por padrão (true).
static PAUSE_ON_EXIT: AtomicBool = AtomicBool::new(true);

// Fase 0.4 F1/F2: Instância global do QualityController
static QUALITY_CONTROLLER: Lazy<Mutex<media_logic::quality::QualityController>> =
    Lazy::new(|| Mutex::new(media_logic::quality::QualityController::new()));

static SCREEN_MODE_OVERRIDE: AtomicU32 = AtomicU32::new(u32::MAX);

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

static LAST_VIDEO_HDR: AtomicU32 = AtomicU32::new(0);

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

unsafe fn log(level: i32, msg: &str) {
    core::log::log_android(level, msg);
}

/// Le uma `*const c_char` vinda do JNI. `None` so em ponteiro nulo ou UTF-8
/// invalido — string vazia (`""`, usada para "sem usuario/senha" = guest no
/// SMB) e um `Some("")` valido, nao `None`.
///
/// JNI's `GetStringUTFChars` returns modified UTF-8, which is not valid UTF-8 for two kinds of
/// character: NUL (the field separator of the internal network URIs) and those above U+FFFF, such
/// as an emoji in a file name.
unsafe fn cstr_to_string(ptr: *const std::os::raw::c_char) -> Option<String> {
    if ptr.is_null() {
        return None;
    }
    let bytes = unsafe { std::ffi::CStr::from_ptr(ptr) }.to_bytes();
    media_logic::modified_utf8::decode(bytes)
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
///
/// # Safety
/// `ptr` must be null or a string this bridge returned, not freed yet.
#[no_mangle]
pub unsafe extern "C" fn free_rust_string(ptr: *mut std::os::raw::c_char) {
    if ptr.is_null() {
        return;
    }
    drop(std::ffi::CString::from_raw(ptr));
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

fn next_player_command(index: usize) -> u64 {
    PLAYER_COMMAND_SEQ[index].fetch_add(1, Ordering::SeqCst) + 1
}

fn is_latest_player_command(index: usize, seq: u64) -> bool {
    PLAYER_COMMAND_SEQ[index].load(Ordering::SeqCst) == seq
}

struct ActiveLutState {
    size: u32,
    data: Vec<u8>,
}

static ACTIVE_LUT: Lazy<RwLock<Option<ActiveLutState>>> = Lazy::new(|| RwLock::new(None));
static LUT_GENERATION_COUNTER: AtomicU64 = AtomicU64::new(0);
