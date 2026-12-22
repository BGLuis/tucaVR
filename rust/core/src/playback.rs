use crate::audio_decoder::AudioDecoder;
use crate::decoder::HwDecoder;
use crate::demuxer::Demuxer;
use crate::sync::SyncManager;
use crate::texture::TextureOutput;
use audio::output::AudioOutput;
use ndk::media::media_format::MediaFormat;
use std::sync::atomic::{AtomicBool, AtomicI32, AtomicU32, AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant};

// P-05: tid das 3 threads do pipeline,
// reportado pra C++ registrar como thread critica ao runtime XR via
// xrSetAndroidApplicationThreadKHR (rust/bridge/src/lib.rs expoe getters que leem estas
// estaticas — C++ e o unico com acesso ao XrSession, entao o registro em si acontece la; aqui
// so publicamos o tid). 0 = a thread ainda nao subiu.
pub static DEMUX_THREAD_TID: AtomicI32 = AtomicI32::new(0);
pub static VIDEO_THREAD_TID: AtomicI32 = AtomicI32::new(0);
pub static AUDIO_THREAD_TID: AtomicI32 = AtomicI32::new(0);

/// RAM total do dispositivo em bytes, reportada uma vez pelo lado Kotlin
/// (`ActivityManager.MemoryInfo.totalMem`, ver `set_device_total_memory_bytes`
/// na bridge) — usada pelo `buffer_gate` para escalar o teto do buffer
/// profundo pausado (ver `media_logic::buffer_gate::paused_byte_ceiling_for_device`)
/// em vez de um numero fixo, entao um aparelho futuro com menos/mais RAM que o Quest 3
/// recebe automaticamente um teto proporcionalmente menor/maior (dentro dos
/// limites min/max do `buffer_gate`). `0` = ainda nao reportado (ex.: um
/// load_at() disparado antes do primeiro report, ou plataforma nao-Android
/// nos testes) — `paused_byte_ceiling_for_device` trata isso caindo no valor
/// fixo pre-existente.
pub static DEVICE_TOTAL_MEMORY_BYTES: AtomicU64 = AtomicU64::new(0);

/// When the next video packet arrives with more delay than this threshold relative
/// to the master clock, non-key packets are dropped without decoding until the next
/// keyframe (see video_thread). Without this, persistent delay (e.g. decoding slower
/// than required playback speed, such as 2x at 8K60) never recovers — dropping late frames
/// at render time (via late_skip_sec) alone only discards frames at presentation without
/// reducing the queue backlog, causing delay to grow indefinitely.
const CATCH_UP_SKIP_THRESHOLD_SEC: f64 = 0.5;

/// Quantas vezes seguidas a thread de demux tenta retomar perto da ultima
/// posicao de video conhecida (em vez de reiniciar do byte 0 do arquivo)
/// apos um erro de leitura, antes de cair pro ultimo recurso (seek pro
/// inicio). Achado desta sessao (analise de sessoes de telemetria com
/// stalls de dezenas de segundos via SFTP):
/// o codigo anterior reiniciava do ZERO em QUALQUER erro de leitura —
/// inclusive um soluco transitorio de rede plenamente normal (confirmado
/// via rust/protocols/src/bin/speed_test.rs: o link real oscila mas nunca
/// fica parado por segundos numa leitura sequencial simples) — e o loop da
/// thread de demux nao tinha backoff nenhum, entao uma rede ruim persistente
/// virava "reinicia do zero -> falha nas mesmas condicoes -> reinicia do
/// zero de novo" repetidamente, cada volta custando ate ~20s so no retry
/// interno do cliente SFTP (ver SFTP_READ_TIMEOUT/SFTP_CONNECT_TIMEOUT em
/// rust/protocols/src/sftp/mod.rs). Alem do freeze, isso fazia o video
/// voltar pro comeco de forma invisivel na telemetria (o seek(0,..) direto
/// no AVFormatContext nao passa pelo canal DemuxCommand::SeekTo, entao nem
/// seek_latency_ms nem a epoch da sessao refletiam o que aconteceu).
const READ_ERROR_MAX_RESUME_ATTEMPTS: u32 = 3;

/// Base e teto do backoff com jitter entre tentativas de retomada apos erro
/// de leitura (ver `media_logic::retry_backoff::backoff_with_jitter`). O
/// cliente de rede (SFTP/SMB/etc.) ja tem seu proprio retry/reconnect
/// interno com timeouts de varios segundos (ver comentario acima) — este
/// backoff extra e so uma protecao barata contra um erro que por algum
/// outro motivo volte instantaneamente (ex.: arquivo local corrompido), pra
/// nao girar a thread de demux num loop apertado sem ceder CPU. Substituiu
/// o antigo delay fixo de 400ms: sem jitter, sessoes diferentes se
/// recuperando do mesmo problema de rede (ex.: Wi-Fi caiu pra varios
/// clientes juntos) tendem a re-tentar em uníssono.
const READ_ERROR_BACKOFF_BASE: Duration = Duration::from_millis(400);
const READ_ERROR_BACKOFF_CAP: Duration = Duration::from_secs(5);

/// Alvos do buffer "estilo YouTube" (ver
/// `media_logic::buffer_gate::BufferTargets`) — valores aprovados para o
/// rollout inicial; ajustar depois com telemetria real de device (o CSV ja
/// expõe `video_q_depth`/`net_mbs`, ver `docs/DEBUGGING.md`).
const BUFFER_TARGETS: media_logic::buffer_gate::BufferTargets =
    media_logic::buffer_gate::BufferTargets {
        playing_local_sec: 2.0,
        playing_network_sec: 8.0,
        paused_target_sec: 25.0,
        resume_hysteresis: 0.8,
    };

// Teto de bytes do buffer profundo pausado: nao e mais uma constante fixa
// aqui — ver `media_logic::buffer_gate::paused_byte_ceiling_for_device`,
// chamada no ponto de uso (dentro de `load_at`) com `DEVICE_TOTAL_MEMORY_BYTES`,
// pra escalar pela RAM real do aparelho em vez de um numero cravado pro
// Quest 3. So se aplica pausado (tocando, os alvos em segundos do
// BUFFER_TARGETS acima já mantêm o consumo de memória pequeno o bastante
// pra não precisar de teto separado): em conteúdo 8K/360° (100-150Mbps), os
// 25s de `paused_target_sec` cheios passariam de 300-450MB sem este teto.

/// Envia `item` no canal com timeout, checando `is_running` entre
/// tentativas — evita bloquear para sempre se o consumidor parou de
/// drenar o canal (ex: durante shutdown) sem ter sido explicitamente
/// desconectado ainda. Retorna `false` se abortou (is_running virou
/// false, ou o receiver foi derrubado).
fn try_send_until_stopped<T>(
    sender: &crossbeam_channel::Sender<T>,
    mut item: T,
    is_running: &Mutex<bool>,
) -> bool {
    loop {
        match sender.send_timeout(item, std::time::Duration::from_millis(100)) {
            Ok(()) => return true,
            Err(crossbeam_channel::SendTimeoutError::Timeout(returned)) => {
                item = returned;
                if !*is_running.lock().unwrap() {
                    return false;
                }
            }
            Err(crossbeam_channel::SendTimeoutError::Disconnected(_)) => return false,
        }
    }
}

/// Envia amostra de áudio checando `is_running` e `reopen_requested` entre tentativas —
/// se a saída de áudio desconectar, aborta o envio para que a thread possa reabrir o stream (#171).
fn try_send_sample_until_stopped(
    sender: &crossbeam_channel::Sender<f32>,
    mut item: f32,
    is_running: &Mutex<bool>,
    reopen_requested: &AtomicBool,
) -> bool {
    if reopen_requested.load(Ordering::SeqCst) {
        return false;
    }
    loop {
        match sender.send_timeout(item, std::time::Duration::from_millis(50)) {
            Ok(()) => return true,
            Err(crossbeam_channel::SendTimeoutError::Timeout(returned)) => {
                item = returned;
                if !*is_running.lock().unwrap() || reopen_requested.load(Ordering::SeqCst) {
                    return false;
                }
            }
            Err(crossbeam_channel::SendTimeoutError::Disconnected(_)) => return false,
        }
    }
}

/// Audio packets per second of the selected track, from its sample rate and frame size. A track
/// that does not report them counts as 50 per second, the shortest common frame (20 ms Opus; AAC
/// at 48 kHz is 47); no audio track gives 0.0.
fn audio_packets_per_sec(demuxer: &Demuxer) -> f64 {
    let Some(stream) = demuxer
        .audio_stream_index
        .and_then(|idx| demuxer.input_context.stream(idx))
    else {
        return 0.0;
    };
    let params = stream.parameters();
    // SAFETY: `params` outlives the pointer, which is only read here.
    let (sample_rate, frame_size) = unsafe {
        let p = params.as_ptr();
        if p.is_null() {
            (0, 0)
        } else {
            ((*p).sample_rate, (*p).frame_size)
        }
    };
    if sample_rate > 0 && frame_size > 0 {
        f64::from(sample_rate) / f64::from(frame_size)
    } else {
        50.0
    }
}

/// Fonte de aleatoriedade barata para o jitter do backoff (ver
/// `media_logic::retry_backoff::backoff_with_jitter`) — não precisa
/// qualidade criptográfica, só evitar que sessões diferentes se recuperando
/// do mesmo problema de rede retentem exatamente no mesmo instante. Evita
/// puxar a crate `rand`, que não existe em nenhum `Cargo.toml` do workspace
/// hoje.
fn cheap_rand_unit() -> f64 {
    let nanos = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.subsec_nanos())
        .unwrap_or(0);
    (nanos % 1_000_000_000) as f64 / 1_000_000_000.0
}

/// The failure that retires the current video decoder, or `None` while the run of errors is
/// still below the reload threshold (see `media_logic::decoder_recovery`).
fn escalate_decoder_error(
    recovery: &mut media_logic::decoder_recovery::DecoderRecovery,
    error: String,
) -> Option<(media_logic::decoder_recovery::RecoveryAction, String)> {
    match recovery.on_error() {
        media_logic::decoder_recovery::RecoveryAction::Continue => None,
        action => Some((action, error)),
    }
}

/// What the video decoder's `MediaFormat` is built from. `MediaFormat` is not `Send` (ndk 0.9),
/// so the video thread keeps this and builds a new format when it recreates the decoder (#179).
struct VideoFormatSpec {
    mime: &'static str,
    keys: Vec<(&'static str, media_logic::codec::FormatValue)>,
    color_standard: i32,
    color_range: Option<i32>,
    color_transfer: i32,
}

impl VideoFormatSpec {
    fn media_format(&self) -> MediaFormat {
        let mut format = MediaFormat::new();
        format.set_str("mime", self.mime);
        // Realtime decoding priority (0 = realtime / low latency).
        format.set_i32("priority", 0);
        for (key, value) in &self.keys {
            match *value {
                media_logic::codec::FormatValue::I32(v) => format.set_i32(key, v),
                media_logic::codec::FormatValue::F32(v) => format.set_f32(key, v),
            }
        }
        format.set_i32("color-standard", self.color_standard);
        if let Some(range) = self.color_range {
            format.set_i32("color-range", range);
        }
        format.set_i32("color-transfer", self.color_transfer);
        format
    }
}

/// Subtrai `amount` de `counter` sem estourar por baixo (satura em 0) —
/// usado pelos contadores de bytes enfileirados (`video_bytes_queued`/
/// `audio_bytes_queued`, ver buffer_gate em `load_at`). Um `fetch_sub` cru
/// faria wraparound silencioso pra perto de `u64::MAX` se o consumidor
/// descontasse mais do que o produtor somou (ex.: corrida entre reset de
/// sessão e uma última leitura em voo) — um teto de bytes lido como
/// "quase infinito" travaria o gate de buffer pra sempre.
fn saturating_sub_u64(counter: &AtomicU64, amount: u64) {
    let mut current = counter.load(Ordering::Relaxed);
    loop {
        let new = current.saturating_sub(amount);
        match counter.compare_exchange_weak(current, new, Ordering::Relaxed, Ordering::Relaxed) {
            Ok(_) => break,
            Err(actual) => current = actual,
        }
    }
}

enum DemuxCommand {
    SeekTo(f64),
}

struct TaggedPacket {
    epoch: u64,
    packet: ffmpeg_next::Packet,
}

/// Estado e threads de uma unica "geracao" de playback (um load_at()).
/// Cada load_at() cria uma sessao nova com suas proprias flags
/// is_running/is_playing, em vez de reaproveitar as flags da sessao
/// anterior. Isso evita o bug em que stop() seguido rapidamente de um
/// novo load_at() (como em seek()) reativa a mesma flag antes das
/// threads antigas notarem que deveriam parar, fazendo com que threads
/// de gerações diferentes fiquem escrevendo ao mesmo tempo na mesma
/// textura/saida de audio compartilhadas.
struct PlaybackSession {
    // Flags is_playing/is_running independentes desta geracao — ver
    // `media_logic::session::Generation` para o contrato testado
    // (rust/media-logic/src/session.rs) que este struct agora usa em vez de
    // reimplementar a mesma bookkeeping na mao.
    generation: media_logic::session::Generation,
    reopen_requested: Arc<AtomicBool>,
    demux_thread: Option<thread::JoinHandle<()>>,
    video_thread: Option<thread::JoinHandle<()>>,
    audio_thread: Option<thread::JoinHandle<()>>,
    command_tx: crossbeam_channel::Sender<DemuxCommand>,
    _live: LivePlaybackSession,
}

// Playback sessions alive now, paused ones included: each one holds a video MediaCodec.
// `core::thumbnail` reads it to decide whether a listing thumbnail may take another one.
static LIVE_PLAYBACK_SESSIONS: std::sync::atomic::AtomicUsize =
    std::sync::atomic::AtomicUsize::new(0);

struct LivePlaybackSession;

impl LivePlaybackSession {
    fn new() -> Self {
        LIVE_PLAYBACK_SESSIONS.fetch_add(1, Ordering::SeqCst);
        Self
    }
}

impl Drop for LivePlaybackSession {
    fn drop(&mut self) {
        LIVE_PLAYBACK_SESSIONS.fetch_sub(1, Ordering::SeqCst);
    }
}

/// `true` while a video is loaded for playback, playing or paused.
pub fn playback_active() -> bool {
    LIVE_PLAYBACK_SESSIONS.load(Ordering::SeqCst) > 0
}

/// Video MediaCodec sessions held by playback right now, across every player handle.
pub fn live_playback_sessions() -> usize {
    LIVE_PLAYBACK_SESSIONS.load(Ordering::SeqCst)
}

impl PlaybackSession {
    /// A session whose threads stopped on their own (#179) is not playing, whatever a play that
    /// raced with that stop wrote, so the next toggle reaches the reload (see `needs_reload`).
    fn is_playing(&self) -> bool {
        self.generation.is_running() && self.generation.is_playing()
    }

    fn set_playing(&self, playing: bool) {
        self.generation.set_playing(playing);
    }

    fn request_audio_reopen(&self) {
        self.reopen_requested.store(true, Ordering::SeqCst);
    }

    /// Sinaliza todas as threads da sessao para pararem e espera
    /// (join) elas de fato terminarem antes de retornar. Isso
    /// substitui o antigo `sleep(150ms)` "no chute" por uma garantia
    /// real de que nenhuma thread da geracao antiga segue viva.
    fn stop_and_join(mut self) {
        let handles: Vec<_> = [
            self.demux_thread.take(),
            self.video_thread.take(),
            self.audio_thread.take(),
        ]
        .into_iter()
        .flatten()
        .collect();

        // Generation::stop_and_join sinaliza is_running=false, is_playing=true
        // (acorda threads paradas no sleep(50ms) do ramo "pausado") e so
        // entao faz join() de cada handle.
        self.generation.stop_and_join(handles);
    }
}

pub struct PlaybackController {
    texture_output: Arc<Mutex<TextureOutput>>,
    audio_output: Arc<Mutex<Option<AudioOutput>>>,
    sync_manager: Arc<SyncManager>,
    session: Option<PlaybackSession>,
    current_path: Option<String>,
    duration: f64,
    // Persistido entre load_at() (o AudioOutput e recriado a cada troca de
    // video, mas o volume escolhido pelo usuario deve sobreviver a isso).
    volume: f32,
    // f32 (bits) compartilhado com o SyncManager e com a thread de audio
    // da sessao atual, para poder mudar a velocidade em tempo real sem
    // precisar recriar a sessao inteira.
    speed_bits: Arc<AtomicU32>,
    // Posicao ordinal da trilha de audio desejada (0 = primeira). Aplicada
    // no proximo load_at() — trocar de trilha ainda exige um reload, como
    // seek() ja faz.
    desired_audio_track: usize,
    audio_track_count: usize,
    available_audio_tracks: Vec<media_logic::track_info::AudioTrackInfo>,
    detected_screen_mode: u32,
    initial_pose: Option<media_logic::format3d::ProjectionPose>,
    // T-HDR: transfer characteristic (EOTF) do stream de video atual,
    // detectada uma vez em load_at() a partir do que o FFmpeg reporta (ver
    // media_logic::color) — exposta pro C++ (bridge) escolher o pipeline
    // Vulkan certo (BT.709/SDR vs. BT.2020+tonemap pra PQ/HLG). SDR e o
    // default seguro antes do primeiro load_at() ou se o container nao
    // informa nada (mesma suposicao implicita que o pipeline sempre teve).
    hdr_transfer: media_logic::color::TransferFunction,
    video_fps: f32,
    video_sar: (u32, u32),
    auto_paused: bool,
    // Instrumentacao (docs/DEBUGGING.md), capturada em load_at() antes de
    // mover o Demuxer/HwDecoder pra dentro das threads de sessao — ver
    // getters no fim do impl. `None`/valores zerados antes do primeiro load.
    network_stats: Option<Arc<protocols::prefetch::PrefetchStats>>,
    video_queue: Option<crossbeam_channel::Sender<TaggedPacket>>,
    // F4: audio_tx sempre existiu (ver
    // load_at), mas so video_queue guardava o clone pra observabilidade — a fila de audio
    // era invisivel de fora, sem jeito de saber se o gargalo era decode/consumo de audio.
    audio_queue: Option<crossbeam_channel::Sender<TaggedPacket>>,
    frames_output: Option<Arc<std::sync::atomic::AtomicU64>>,
    frames_dropped: Option<Arc<std::sync::atomic::AtomicU64>>,
    // F4: decode_packet() descartava o Result inteiro (`let _ = ...`) — sem isto, um erro de
    // decode persistente era indistinguivel de "sem erro nenhum" na telemetria. Mesmo padrao
    // de frames_output/frames_dropped acima: vem de HwDecoder::metrics(), reatribuido a cada
    // load_at() (contador por sessao, nao cumulativo entre arquivos).
    decode_errors: Option<Arc<std::sync::atomic::AtomicU64>>,
    // F4: pacote corrompido/invalido descartado silenciosamente pelo demuxer (ver demuxer.rs).
    // Mesmo padrao de network_stats acima: vem de Demuxer::corrupt_packets, por sessao.
    demux_corrupt_packets: Option<Arc<std::sync::atomic::AtomicU64>>,
    // Conexao de rede reaproveitavel entre seeks no mesmo path (so SFTP por
    // enquanto) — ver `crate::demuxer::ConnectionCache`.
    connection_cache: crate::demuxer::ConnectionCache,
    seek_started_at: Arc<Mutex<Option<Instant>>>,
    seek_latency_ms: Arc<AtomicU32>,
    // F4: fases do load_at() — antes so
    // logadas (log_info!), agora tambem consultaveis sem grep no logcat. Mesmo padrao de
    // seek_latency_ms acima: sobrevivem a troca de sessao, sobrescritas a cada load_at().
    load_phase_demux_open_ms: Arc<AtomicU32>,
    load_phase_decoder_ready_ms: Arc<AtomicU32>,
    load_phase_audio_ready_ms: Arc<AtomicU32>,
    // f32 bits of the smoothed A/V drift (ms), see media_logic::sync::av_drift_ema_ms.
    av_drift_ms: Arc<AtomicU32>,
    // "Buffer estilo YouTube" (ver rust/media-logic/src/buffer_gate.rs): DTS
    // (bits de f64, convertido em segundos) do ultimo pacote de video que a
    // thread de demux enfileirou com sucesso, publicado a cada pacote — DTS
    // e nao PTS de proposito, porque pacotes saem do demuxer em ORDEM DE
    // DECODE e com B-frames o PTS nao e monotonico nessa ordem (ver
    // comentario no ponto de escrita, dentro de load_at). Usado tanto pelo
    // proprio gate (calcular buffered_sec) quanto pelo getter exposto na
    // bridge (get_buffered_ahead_sec). Resetado em load_at()/seek()/EOF/
    // erro pra posicao de destino, senao um valor de sessao/epoca anterior
    // faria o gate achar (por um instante) que ja ha buffer de sobra e
    // travar a leitura logo apos abrir/buscar/perder-e-retomar.
    last_enqueued_video_dts_bits: Arc<AtomicU64>,
    // Bytes fisicamente enfileirados (pacotes comprimidos, pre-decode) nos
    // canais video_tx/audio_tx agora — teto independente do alvo em
    // segundos do buffer_gate (ver paused_byte_ceiling_for_device, escalado
    // por DEVICE_TOTAL_MEMORY_BYTES), pra nao estourar memoria em conteudo
    // 8K/360 mesmo bufferizando bem a frente pausado.
    video_bytes_queued: Arc<AtomicU64>,
    audio_bytes_queued: Arc<AtomicU64>,
    // T-decode-present-split: quantos frames o MediaCodec ja decodificou
    // mas a video_thread ainda nao liberou/mostrou (fila `pending` local
    // ao loop, ver comentario la) — publicado a cada volta do loop, so
    // pra debug (docs/DEBUGGING.md). Pendurando perto do maximo do pool de
    // output buffers do hardware de forma sustentada = apresentacao nao
    // esta acompanhando o decode.
    video_present_pending: Arc<AtomicU32>,
    // Legendas (SRT / WebVTT / ASS / PGS — Fase 0.2/0.3, #306)
    subtitles: media_logic::subtitle_store::SubtitleStore,
    selected_subtitle_track: i32,
    subtitle_offset_ms: i64,
    available_subtitle_tracks: Vec<crate::subtitle_loader::SubtitleTrackInfo>,
    // T7.6 — idioma do sistema (ex.: "pt-BR"), usado para auto-selecionar uma
    // faixa embutida quando o usuário não escolheu nenhuma.
    preferred_subtitle_language: Option<String>,
    // Second-screen player (#48): decodes video only, so two players never need audio mixing,
    // and leaves the *_THREAD_TID statics to the primary, whose threads C++ registers with XR.
    secondary: bool,
}

impl PlaybackController {
    pub fn new() -> Self {
        let speed_bits = Arc::new(AtomicU32::new(1.0f32.to_bits()));
        Self {
            texture_output: Arc::new(Mutex::new(TextureOutput::new())),
            audio_output: Arc::new(Mutex::new(None)),
            sync_manager: Arc::new(SyncManager::new(speed_bits.clone(), 0.0)),
            session: None,
            current_path: None,
            duration: 0.0,
            volume: 1.0,
            speed_bits,
            desired_audio_track: 0,
            audio_track_count: 0,
            available_audio_tracks: Vec::new(),
            detected_screen_mode: 0,
            initial_pose: None,
            hdr_transfer: media_logic::color::TransferFunction::Sdr,
            video_fps: 0.0,
            video_sar: (1, 1),
            auto_paused: false,
            network_stats: None,
            video_queue: None,
            audio_queue: None,
            frames_output: None,
            frames_dropped: None,
            decode_errors: None,
            demux_corrupt_packets: None,
            connection_cache: crate::demuxer::ConnectionCache::default(),
            seek_started_at: Arc::new(Mutex::new(None)),
            seek_latency_ms: Arc::new(AtomicU32::new(0)),
            load_phase_demux_open_ms: Arc::new(AtomicU32::new(0)),
            load_phase_decoder_ready_ms: Arc::new(AtomicU32::new(0)),
            load_phase_audio_ready_ms: Arc::new(AtomicU32::new(0)),
            av_drift_ms: Arc::new(AtomicU32::new(0.0f32.to_bits())),
            last_enqueued_video_dts_bits: Arc::new(AtomicU64::new(0.0f64.to_bits())),
            video_bytes_queued: Arc::new(AtomicU64::new(0)),
            audio_bytes_queued: Arc::new(AtomicU64::new(0)),
            video_present_pending: Arc::new(AtomicU32::new(0)),
            subtitles: media_logic::subtitle_store::SubtitleStore::new(),
            selected_subtitle_track: -1,
            subtitle_offset_ms: 0,
            available_subtitle_tracks: Vec::new(),
            preferred_subtitle_language: None,
            secondary: false,
        }
    }

    /// Controller for a non-primary handle; see the `secondary` field.
    pub fn new_secondary() -> Self {
        Self {
            secondary: true,
            ..Self::new()
        }
    }

    /// Erro retornado (se houver) precisa ser reportado pelo chamador via
    /// `set_last_playback_error` (ver `bridge::seek_video_playback`) — sem
    /// isso, uma falha aqui era inteiramente silenciosa: antes do frame
    /// congelado (T-seek-ux) isso pelo menos aparecia como tela preta
    /// obviamente quebrada; agora fica esperando atras do ultimo frame,
    /// parecendo "travado" em vez de "erro", se ninguem repassar o erro.
    pub fn seek(&mut self, position_sec: f64) -> Result<(), String> {
        let Some(path) = self.current_path.clone() else {
            return Ok(());
        };

        *self.seek_started_at.lock().unwrap() = Some(Instant::now());

        // A session stopped by a fatal decoder error may still have its demux thread for a moment;
        // a SeekTo sent to it would be lost, so such a session takes the reload below.
        if let Some(session) = self.session.as_ref().filter(|_| !self.needs_reload()) {
            // Signal seek interruption to unblock any waiting read_packet() call
            // and let the top of the demux loop handle the SeekTo command (#173).
            session.generation.trigger_seek();
            if session
                .command_tx
                .send(DemuxCommand::SeekTo(position_sec))
                .is_ok()
            {
                return Ok(());
            }
        }

        let was_playing = self.is_playing();
        self.reload_same_file(&path, position_sec)
            .map_err(|e| e.to_string())?;
        if !was_playing {
            self.pause();
        }
        Ok(())
    }

    pub fn load(&mut self, path: &str) -> Result<(), Box<dyn std::error::Error>> {
        self.load_at(path, 0.0)
    }

    pub fn load_at(
        &mut self,
        path: &str,
        start_time: f64,
    ) -> Result<(), Box<dyn std::error::Error>> {
        let load_started_at = Instant::now();
        {
            let mut marker = self.seek_started_at.lock().unwrap();
            if marker.is_none() {
                *marker = Some(load_started_at);
            }
        }

        // Reset subtitle buffers for the new session before stopping the old session (#306).
        let subtitle_session_gen = self.subtitles.begin_session();
        // Garante que a geracao anterior (se houver) esta totalmente
        // parada antes de tocar em qualquer estado compartilhado.
        if let Some(session) = self.session.take() {
            session.stop_and_join();
        }

        self.current_path = Some(path.to_string());
        let generation = media_logic::session::Generation::new();
        let interrupt = generation.interrupt_handle();
        let mut demuxer = Demuxer::open(path, Some(&mut self.connection_cache), Some(interrupt))
            .map_err(|e| e.to_string())?;
        crate::log_info!(
            "load_at: demux_open={}ms",
            load_started_at.elapsed().as_millis()
        );
        self.load_phase_demux_open_ms.store(
            load_started_at
                .elapsed()
                .as_millis()
                .min(u128::from(u32::MAX)) as u32,
            Ordering::Relaxed,
        );
        self.network_stats = demuxer.network_stats.clone();
        self.demux_corrupt_packets = Some(demuxer.corrupt_packets.clone());
        self.audio_track_count = demuxer.audio_streams.len();
        self.desired_audio_track = self.audio_track_index();
        demuxer.select_audio_track(self.desired_audio_track);
        self.available_audio_tracks.clear();
        for (i, &stream_idx) in demuxer.audio_streams.iter().enumerate() {
            if let Some(stream) = demuxer.input_context.stream(stream_idx) {
                let meta = stream.metadata();
                let lang = meta.get("language").unwrap_or_default().to_string();
                let title = meta.get("title").unwrap_or_default().to_string();
                let params = stream.parameters();
                let codec = params.id().name().to_string();
                let (channels, sample_rate) = unsafe {
                    let p = params.as_ptr();
                    if p.is_null() {
                        (2, 48000)
                    } else {
                        let ch = (*p).ch_layout.nb_channels;
                        let sr = (*p).sample_rate;
                        (
                            if ch > 0 { ch as u32 } else { 2 },
                            if sr > 0 { sr as u32 } else { 48000 },
                        )
                    }
                };
                self.available_audio_tracks
                    .push(media_logic::track_info::AudioTrackInfo {
                        index: i,
                        codec,
                        language: lang,
                        title: if title.is_empty() {
                            format!("Track {}", i + 1)
                        } else {
                            title
                        },
                        channels,
                        sample_rate,
                    });
            }
        }
        self.duration = demuxer.input_context.duration() as f64 / 1_000_000.0;

        let video_idx = demuxer.video_stream_index.ok_or("No video stream")?;
        let mut width = 1920;
        let mut height = 1080;
        let mut codec_id = ffmpeg_next::codec::Id::None;
        let mut video_fps = 0.0f32;
        let mut transfer_function = media_logic::color::TransferFunction::Sdr;
        let mut avcol_spc = 2; // AVCOL_SPC_UNSPECIFIED
        let mut avcol_range = 0; // AVCOL_RANGE_UNSPECIFIED
        let mut video_sar = (1, 1);
        if let Some(stream) = demuxer.input_context.stream(video_idx) {
            codec_id = stream.parameters().id();
            let avg_fps = stream.avg_frame_rate();
            if avg_fps.denominator() > 0 {
                video_fps = avg_fps.numerator() as f32 / avg_fps.denominator() as f32;
            }
            if let Ok(decoder) =
                ffmpeg_next::codec::context::Context::from_parameters(stream.parameters())
            {
                if let Ok(video_decoder_ctx) = decoder.decoder().video() {
                    width = video_decoder_ctx.width() as u32;
                    height = video_decoder_ctx.height() as u32;
                    // T-HDR: le a transfer characteristic (EOTF) que o
                    // container/codec declarou pra este stream — ver
                    // media_logic::color pro porque do numero cru em vez
                    // do tipo do ffmpeg-next (media-logic nao depende dele).
                    let trc: ffmpeg_next::ffi::AVColorTransferCharacteristic =
                        video_decoder_ctx.color_transfer_characteristic().into();
                    transfer_function = media_logic::color::from_avcol_trc(trc as i32);
                    let spc: ffmpeg_next::ffi::AVColorSpace =
                        video_decoder_ctx.color_space().into();
                    avcol_spc = spc as i32;
                    let range: ffmpeg_next::ffi::AVColorRange =
                        video_decoder_ctx.color_range().into();
                    avcol_range = range as i32;
                    let codec_sar = video_decoder_ctx.aspect_ratio();
                    let stream_sar = unsafe { (*stream.as_ptr()).sample_aspect_ratio };
                    video_sar = media_logic::sar::preferred_sar(
                        (stream_sar.num, stream_sar.den),
                        (codec_sar.numerator(), codec_sar.denominator()),
                    );
                }
            }
        }
        self.hdr_transfer = transfer_function;
        self.video_fps = video_fps;
        self.video_sar = video_sar;

        let (mut fmt3d, confidence, pose) =
            crate::format3d_detect::detect(&demuxer, path, width, height);
        if fmt3d == media_logic::format3d::Format3D::Flat2D
            && confidence == media_logic::format3d::DetectionConfidence::Default
        {
            if let Some(promoted) = crate::format3d_detect::detect_visual_sample(&mut demuxer) {
                fmt3d = promoted;
            }
        }
        self.detected_screen_mode = fmt3d.to_screen_mode_index();
        self.initial_pose = pose;

        // Descoberta de legendas sidecar (.srt/.vtt) e trilhas embutidas (T9.1, T9.6)
        self.available_subtitle_tracks = crate::subtitle_loader::probe_sidecar_subtitles(path);
        for (i, &stream_idx) in demuxer.subtitle_streams.iter().enumerate() {
            let (lang, title) = if let Some(stream) = demuxer.input_context.stream(stream_idx) {
                let meta = stream.metadata();
                (
                    meta.get("language").unwrap_or_default().to_string(),
                    meta.get("title").unwrap_or_default().to_string(),
                )
            } else {
                (String::new(), String::new())
            };
            self.available_subtitle_tracks
                .push(crate::subtitle_loader::SubtitleTrackInfo {
                    title: if title.is_empty() {
                        format!("Track {}", i + 1)
                    } else {
                        title
                    },
                    language: lang,
                    is_external: false,
                    source_path: None,
                    stream_index: Some(stream_idx),
                });
        }
        let subtitle_track_to_load = if self.selected_subtitle_track >= 0
            && (self.selected_subtitle_track as usize) < self.available_subtitle_tracks.len()
        {
            Some(self.selected_subtitle_track as usize)
        } else if self.selected_subtitle_track < 0 && !self.available_subtitle_tracks.is_empty() {
            // T7.6 — no user selection: auto-select the track matching the system language.
            if let Some(lang) = &self.preferred_subtitle_language {
                let langs: Vec<String> = self
                    .available_subtitle_tracks
                    .iter()
                    .map(|t| t.language.clone())
                    .collect();
                if let Some(idx) =
                    media_logic::subtitle::match_subtitle_language(&langs, lang.as_str())
                {
                    self.selected_subtitle_track = idx as i32;
                    Some(idx)
                } else {
                    None
                }
            } else {
                None
            }
        } else {
            None
        };

        // O Quest 3 (MediaCodec) exige o mime correto do decoder de hardware;
        // usar "video/avc" para um stream HEVC falha ou decodifica lixo.
        // VP9/AV1 nao usam framing NAL (avcC/hvcC) — os pacotes ja vem no
        // formato bruto que o MediaCodec espera, converter pra Annex-B
        // corromperia os dados.
        let (mime, video_is_nal_based) = crate::decoder::mime_for_codec_id(codec_id)?;

        let mut tex = self.texture_output.lock().unwrap();
        // Allocate with exact size of the video
        tex.allocate(width, height).map_err(|e| e.to_string())?;
        let window = tex.get_window();
        drop(tex);

        if start_time > 0.0 {
            let target_ts = (start_time * 1000000.0) as i64;
            let _ = demuxer.input_context.seek(target_ts, ..);
        }

        // With realtime priority the codec sizes its clocks and bandwidth from the frame rate
        // (MediaFormat KEY_FRAME_RATE / KEY_OPERATING_RATE). Without it, an 8192x4096 HEVC
        // stream at ~122 Mbps decoded at ~47-57 of 60 fps on Quest 3.
        let configured_speed_bits = self.speed_bits.load(Ordering::Relaxed);
        let decoder_fps = media_logic::codec::max_frame_rate(mime, video_fps, &demuxer.variants);
        let format_keys = media_logic::codec::adaptive_format_keys(
            mime,
            width,
            height,
            video_fps,
            &demuxer.variants,
            f32::from_bits(configured_speed_bits),
        );
        crate::log_info!("decoder format: {:?}", format_keys);
        let max_dim = width.max(height);

        // Repassa ao MediaCodec o espaco de cor declarado pelo container: o
        // dataspace do buffer decodificado vira o `suggestedYcbcrModel/Range`
        // que o caminho Vulkan usa pra criar a conversao YCbCr
        // (GetOrImportVideoFrame). Valores de android.media.MediaFormat:
        // COLOR_TRANSFER_SDR_VIDEO=3, COLOR_TRANSFER_ST2084=6, COLOR_TRANSFER_HLG=7.
        let format_spec = VideoFormatSpec {
            mime,
            keys: format_keys,
            color_standard: media_logic::color::media_format_color_standard(
                transfer_function,
                avcol_spc,
                height,
            ),
            color_range: media_logic::color::media_format_color_range(avcol_range),
            color_transfer: match transfer_function {
                media_logic::color::TransferFunction::Sdr => 3,
                media_logic::color::TransferFunction::Pq => 6,
                media_logic::color::TransferFunction::Hlg => 7,
            },
        };

        if max_dim >= 7000 && video_fps > 30.0 {
            crate::log_warn!(
                "Aviso de capacidade 8K: Conteúdo {}x{} a {:.1} fps detectado. Hardware móvel XR2 opera no limite de throughput de decode.",
                width, height, video_fps
            );
        }

        let video_decoder = HwDecoder::new_configured_and_started(
            mime,
            &format_spec.media_format(),
            window.as_ref(),
        )
        .map_err(|e| e.to_string())?;
        let (frames_output, frames_dropped, decode_errors) = video_decoder.metrics();
        self.frames_output = Some(frames_output);
        self.frames_dropped = Some(frames_dropped);
        self.decode_errors = Some(decode_errors);
        crate::log_info!(
            "load_at: decoder_ready={}ms",
            load_started_at.elapsed().as_millis()
        );
        self.load_phase_decoder_ready_ms.store(
            load_started_at
                .elapsed()
                .as_millis()
                .min(u128::from(u32::MAX)) as u32,
            Ordering::Relaxed,
        );

        let mut sps_pps = None;
        if let Some(ed) = demuxer.get_video_extradata() {
            sps_pps = match codec_id {
                ffmpeg_next::codec::Id::HEVC => crate::hevc::extract_vps_sps_pps(&ed),
                ffmpeg_next::codec::Id::H264 => crate::h264::extract_sps_pps(&ed),
                ffmpeg_next::codec::Id::AV1 => crate::av1::extract_config_obus(&ed),
                // VP9 nao tem SPS/PPS/config OBU em banda: cada keyframe ja
                // carrega dimensao/perfil no proprio bitstream.
                _ => None,
            };
        }

        if self.secondary {
            demuxer.audio_stream_index = None;
        }
        let mut audio_decoder = demuxer
            .audio_stream_index
            .and_then(|idx| AudioDecoder::new(&demuxer.input_context, idx).ok());

        let reopen_requested = Arc::new(AtomicBool::new(false));
        let mut audio_out = None;
        if audio_decoder.is_some() {
            if let Ok(mut out) = AudioOutput::new(reopen_requested.clone()) {
                let _ = out.start();
                audio_out = Some(out);
            }
        }
        crate::log_info!(
            "load_at: audio_ready={}ms",
            load_started_at.elapsed().as_millis()
        );
        self.load_phase_audio_ready_ms.store(
            load_started_at
                .elapsed()
                .as_millis()
                .min(u128::from(u32::MAX)) as u32,
            Ordering::Relaxed,
        );

        if let Ok(mut out_guard) = self.audio_output.lock() {
            // Reaplica o volume persistido (o AudioOutput e recriado a cada load).
            if let Some(out) = &audio_out {
                out.set_volume(self.volume);
            }
            *out_guard = audio_out;
        }

        let mut video_time_base = 0.0;
        if let Some(stream) = demuxer.input_context.stream(video_idx) {
            let tb = stream.time_base();
            video_time_base = f64::from(tb);
        }

        let mut audio_time_base = 0.0;
        if let Some(a_idx) = demuxer.audio_stream_index {
            if let Some(stream) = demuxer.input_context.stream(a_idx) {
                let tb = stream.time_base();
                audio_time_base = f64::from(tb);
            }
        }

        let texture_output_clone = self.texture_output.clone();
        let audio_output_clone = self.audio_output.clone();

        // Sempre parte de um SyncManager limpo por geracao: mais simples
        // e mais previsivel do que tentar "resetar" o anterior.
        // start() precisa de &mut, entao e chamado antes de mover o
        // SyncManager para dentro do Arc (compartilhado com as threads).
        let mut sync_manager = SyncManager::new(self.speed_bits.clone(), start_time);
        sync_manager.start();
        let sync_manager = Arc::new(sync_manager);
        self.sync_manager = sync_manager.clone();
        if start_time > 0.0 {
            self.sync_manager.update_master_clock(start_time);
        }
        // Reseta o estado do buffer_gate para o novo ponto de partida —
        // sem isso, um PTS/contador de bytes deixado pela sessao anterior
        // faria o gate (calculado a partir de last_enqueued_video_dts_bits)
        // achar que ja ha buffer de sobra e travar a demux logo na abertura.
        self.last_enqueued_video_dts_bits
            .store(start_time.to_bits(), Ordering::Relaxed);
        self.video_bytes_queued.store(0, Ordering::Relaxed);
        self.audio_bytes_queued.store(0, Ordering::Relaxed);

        // Safety backstop, no longer the main buffer control (that is the buffer_gate by
        // duration/bytes, below): it only keeps a gate bug from using memory without bound.
        // HLS/DASH size it by time, so that it holds the 8 s network target the ABR measures
        // the buffer against (#183); 300 packets (~5 s at 60 fps) would stop the demux thread
        // first and the gate would never report a full buffer.
        let (video_queue_capacity, audio_queue_capacity) = if demuxer.abr_buffer_level.is_some() {
            let target_sec = BUFFER_TARGETS.playing_network_sec;
            (
                // The fastest variant the ABR can switch to, not the one that opened: the queues
                // keep their size across a switch.
                media_logic::buffer_gate::packet_queue_capacity(target_sec, f64::from(decoder_fps)),
                media_logic::buffer_gate::packet_queue_capacity(
                    target_sec,
                    audio_packets_per_sec(&demuxer),
                ),
            )
        } else {
            (
                media_logic::buffer_gate::PACKET_QUEUE_MIN_CAPACITY,
                media_logic::buffer_gate::PACKET_QUEUE_MIN_CAPACITY,
            )
        };
        let (video_tx, video_rx) = crossbeam_channel::bounded::<TaggedPacket>(video_queue_capacity);
        let (audio_tx, audio_rx) = crossbeam_channel::bounded::<TaggedPacket>(audio_queue_capacity);
        // Clone do Sender so pra poder consultar profundidade (`len()`) de
        // fora da thread de demux — nao envia nada por este handle, ver
        // get_video_queue_depth().
        self.video_queue = Some(video_tx.clone());
        // F4: mesmo motivo do video_queue acima — a fila de audio era invisivel de fora
        // antes disto, ver get_audio_queue_depth().
        self.audio_queue = Some(audio_tx.clone());

        let (command_tx, command_rx) = crossbeam_channel::unbounded::<DemuxCommand>();

        // Epoca da sessao — so a thread de demux escreve (dentro do tratamento
        // de DemuxCommand::SeekTo); video/audio usam pra descartar pacotes de
        // uma epoca ja superada e pra saber quando rearmar o pre-roll (ver TaggedPacket).
        let epoch: Arc<AtomicU64> = Arc::new(AtomicU64::new(0));
        let epoch_d = epoch.clone();
        let epoch_v = epoch.clone();
        let epoch_a = epoch.clone();

        let seek_started_at_v = self.seek_started_at.clone();
        let seek_latency_v = self.seek_latency_ms.clone();
        let av_drift_v = self.av_drift_ms.clone();
        let last_enqueued_video_dts_bits_d = self.last_enqueued_video_dts_bits.clone();
        let video_bytes_queued_d = self.video_bytes_queued.clone();
        let video_bytes_queued_v = self.video_bytes_queued.clone();
        let audio_bytes_queued_d = self.audio_bytes_queued.clone();
        let audio_bytes_queued_a = self.audio_bytes_queued.clone();

        // Flags desta geracao: compartilhadas com Demuxer::open acima (interrupt_handle)
        // e com as threads abaixo (ver media_logic::session::Generation).
        let generation_d = generation.clone();
        let is_playing = generation.is_playing_handle();
        let is_running = generation.is_running_handle();

        let is_playing_v = is_playing.clone();
        let is_playing_a = is_playing.clone();
        let is_playing_d = is_playing.clone();

        let is_running_v = is_running.clone();
        let is_running_a = is_running.clone();
        let is_running_d = is_running.clone();

        // Build inline subtitle decoders from the already-open playback Demuxer so
        // embedded tracks decode packets as playback reads them — zero extra connections
        // and zero full-file linear scans (#306).
        let mut inline_subtitles = crate::subtitle_loader::InlineSubtitleDecoder::from_demuxer(
            &demuxer,
            &self.subtitles,
            subtitle_session_gen,
        );
        // Activate an embedded selection before demux_thread starts so PGS sees the
        // selected stream from packet #1; external sidecars load right after session setup.
        let external_subtitle_to_load = if let Some(idx) = subtitle_track_to_load {
            match self.available_subtitle_tracks.get(idx) {
                Some(t) if t.is_external => Some(idx),
                Some(t) => {
                    if let Some(stream_index) = t.stream_index {
                        self.subtitles.select_embedded_stream(stream_index);
                    }
                    None
                }
                None => None,
            }
        } else {
            None
        };
        let subtitles_d = self.subtitles.clone();

        let publish_thread_tids = !self.secondary;
        // Thread 1: Demuxer
        let sync_d = sync_manager.clone();
        let demux_thread = thread::spawn(move || {
            if publish_thread_tids {
                DEMUX_THREAD_TID.store(unsafe { libc::gettid() }, Ordering::Relaxed);
            }
            // Ultima posicao de video (em segundos) que efetivamente saiu do
            // demuxer com sucesso — alvo da retomada apos erro de leitura
            // (ver READ_ERROR_MAX_RESUME_ATTEMPTS). Comeca em start_time
            // porque e de la que esta sessao de fato partiu.
            let mut last_good_pos_sec: f64 = start_time.max(0.0);
            let mut consecutive_read_errors: u32 = 0;
            // Network source (a PrefetchReader behind it, or HLS/DASH) vs. local/plain http://:
            // decides which BUFFER_TARGETS target the gate uses (see
            // media_logic::buffer_gate::BufferTargets). HLS/DASH have no PrefetchReader, but
            // the local target (2 s) would stall on any segment download slower than that.
            let is_network_source =
                demuxer.network_stats.is_some() || demuxer.abr_buffer_level.is_some();
            let abr_buffer_level = demuxer.abr_buffer_level.clone();
            // False from the start of the session, a seek or a restart until the gate first stops
            // reading on a full buffer: while it fills, the buffer is low by construction, not
            // draining, and reading it as a level would drop the ABR to the lowest variant.
            let mut abr_buffer_filled = false;
            // Runs BEFORE each seek, not after: libavformat may read inside the seek itself (the
            // mpegts demuxer has no read_seek and bisects over packets), and the segment
            // downloads it triggers must not see the pre-seek level.
            let forget_abr_level = |filled: &mut bool| {
                *filled = false;
                if let Some(feed) = &abr_buffer_level {
                    feed.clear();
                }
            };
            let mut buffer_gate_state = media_logic::buffer_gate::GateState::Read;
            loop {
                if !*is_running_d.lock().unwrap() {
                    break;
                }

                if let Ok(DemuxCommand::SeekTo(target_sec)) = command_rx.try_recv() {
                    generation_d.clear_seek();
                    let target_ts = (target_sec * 1_000_000.0) as i64;
                    forget_abr_level(&mut abr_buffer_filled);
                    // Limite superior explícito (..target_ts) força o FFmpeg a encontrar
                    // uma keyframe <= target_ts (AVSEEK_FLAG_BACKWARD), evitando que seeks
                    // para trás saltem para frente. Se falhar, tenta range aberto como fallback.
                    if let Err(e) = demuxer.input_context.seek(target_ts, ..target_ts) {
                        crate::log_warn!(
                            "Demuxer: seek delimitado para {:.2}s falhou ({e}), tentando range aberto",
                            target_sec
                        );
                        let _ = demuxer.input_context.seek(target_ts, ..);
                    }
                    for sub in &mut inline_subtitles {
                        sub.on_seek();
                    }
                    subtitles_d.drop_unclosed_pgs_on_seek(subtitle_session_gen);
                    epoch_d.fetch_add(1, Ordering::SeqCst);
                    // Placeholder ate a thread de video/audio "pousar" e corrigir o
                    // clock pra posicao real (ver PrerollState::take_landing) — so
                    // evita a barra de progresso piscar um valor velho nesse meio-tempo.
                    sync_d.update_master_clock(target_sec);
                    // Seek deliberado do usuario: a posicao de retomada apos um
                    // eventual erro de leitura passa a ser aqui, nao onde a sessao
                    // estava antes, e o orcamento de tentativas "perto da posicao
                    // atual" recomeca do zero.
                    last_good_pos_sec = target_sec.max(0.0);
                    consecutive_read_errors = 0;
                    // Sem isto, buffered_seconds() compararia o PTS bufferizado
                    // ANTES do seek com a posicao nova — apos um seek pra tras,
                    // pareceria que ja ha buffer de sobra e o gate travaria a
                    // leitura bem na hora em que precisa de pacotes novos.
                    last_enqueued_video_dts_bits_d.store(target_sec.to_bits(), Ordering::Relaxed);
                    buffer_gate_state = media_logic::buffer_gate::GateState::Read;
                }

                let buffered_sec = media_logic::buffer_gate::buffered_seconds(
                    f64::from_bits(last_enqueued_video_dts_bits_d.load(Ordering::Relaxed)),
                    sync_d.get_master_clock(),
                );
                if abr_buffer_filled {
                    if let Some(feed) = &abr_buffer_level {
                        feed.publish(buffered_sec, BUFFER_TARGETS.playing_network_sec);
                    }
                }
                let bytes_queued = video_bytes_queued_d.load(Ordering::Relaxed)
                    + audio_bytes_queued_d.load(Ordering::Relaxed);
                let is_paused = !*is_playing_d.lock().unwrap();
                let byte_ceiling = if is_paused {
                    media_logic::buffer_gate::paused_byte_ceiling_for_device(
                        DEVICE_TOTAL_MEMORY_BYTES.load(Ordering::Relaxed),
                    )
                } else {
                    u64::MAX
                };
                buffer_gate_state = media_logic::buffer_gate::next_gate_state(
                    buffer_gate_state,
                    buffered_sec,
                    bytes_queued,
                    &BUFFER_TARGETS,
                    byte_ceiling,
                    is_paused,
                    is_network_source,
                );
                if buffer_gate_state == media_logic::buffer_gate::GateState::Wait {
                    abr_buffer_filled = true;
                    for sub in &mut inline_subtitles {
                        sub.flush_pending_pgs_if_selected(&subtitles_d, subtitle_session_gen);
                    }
                    // Nao consome CPU/rede à toa: o PrefetchReader por tras do
                    // demuxer.read_packet() so avanca quando este chega a ser
                    // chamado, entao esperar aqui tambem pausa o read-ahead de
                    // rede de fato, nao so o empacotamento.
                    thread::sleep(std::time::Duration::from_millis(50));
                    continue;
                }

                let current_epoch = epoch_d.load(Ordering::SeqCst);
                match demuxer.read_packet() {
                    crate::demuxer::ReadPacketOutcome::Packet(idx, packet) => {
                        consecutive_read_errors = 0;
                        let packet_len = packet.data().map(|d| d.len()).unwrap_or(0) as u64;
                        if idx == video_idx {
                            if let Some(pts) = packet.pts() {
                                last_good_pos_sec = (pts as f64 * video_time_base).max(0.0);
                            }
                            // DTS, nao PTS: pacotes saem do demuxer em ORDEM DE
                            // DECODE, e com B-frames o PTS de pacotes sucessivos
                            // NAO e monotonico nessa ordem (ex.: I,P,B,B em
                            // ordem de decode tem PTS fora de ordem — o P vem
                            // antes dos B na fila mas sua PTS e posterior). Usar
                            // PTS aqui fazia buffered_seconds() oscilar
                            // erraticamente (ora parecendo que ja ha buffer de
                            // sobra, ora que nao ha nada), o gate abrir/fechar
                            // sem previsibilidade, e o playback engasgar e
                            // "pular" tentando se recuperar (ver
                            // CATCH_UP_SKIP_THRESHOLD_SEC) — bug real observado
                            // em video com B-frames apos o rollout do buffer_gate.
                            // DTS e monotonico na mesma ordem em que os pacotes
                            // de fato atravessam a fila, entao mede
                            // corretamente "quanto ja foi demuxado a frente do
                            // consumo". Cai para PTS so se o container nao
                            // populou DTS (streams sem B-frames costumam ter
                            // DTS==PTS de qualquer forma).
                            if let Some(dts) = packet.dts().or_else(|| packet.pts()) {
                                let buffer_pos_sec = (dts as f64 * video_time_base).max(0.0);
                                last_enqueued_video_dts_bits_d
                                    .store(buffer_pos_sec.to_bits(), Ordering::Relaxed);
                            }
                            video_bytes_queued_d.fetch_add(packet_len, Ordering::Relaxed);
                            if !try_send_until_stopped(
                                &video_tx,
                                TaggedPacket {
                                    epoch: current_epoch,
                                    packet,
                                },
                                &is_running_d,
                            ) {
                                break;
                            }
                        } else if demuxer.audio_stream_index == Some(idx) {
                            audio_bytes_queued_d.fetch_add(packet_len, Ordering::Relaxed);
                            if !try_send_until_stopped(
                                &audio_tx,
                                TaggedPacket {
                                    epoch: current_epoch,
                                    packet,
                                },
                                &is_running_d,
                            ) {
                                break;
                            }
                        } else if let Some(sub) = inline_subtitles
                            .iter_mut()
                            .find(|s| s.stream_index() == idx)
                        {
                            sub.decode_packet(&packet, &subtitles_d, subtitle_session_gen);
                        }
                    }
                    crate::demuxer::ReadPacketOutcome::Cancelled => {
                        let is_running = *is_running_d.lock().unwrap();
                        match media_logic::session::resolve_cancel_action(
                            generation_d.is_stopped(),
                            is_running,
                        ) {
                            media_logic::session::CancelAction::ExitThread => {
                                crate::log_info!("Demuxer: session stopped, exiting demux thread");
                                break;
                            }
                            media_logic::session::CancelAction::Continue => {
                                generation_d.clear_seek();
                                demuxer.input_context.clear_interrupt();
                                continue;
                            }
                        }
                    }
                    crate::demuxer::ReadPacketOutcome::Eof => {
                        forget_abr_level(&mut abr_buffer_filled);
                        let _ = demuxer.input_context.seek(0, 0..1);
                        for sub in &mut inline_subtitles {
                            sub.on_seek();
                        }
                        subtitles_d.drop_unclosed_pgs_on_seek(subtitle_session_gen);
                        sync_d.reset();
                        last_good_pos_sec = 0.0;
                        consecutive_read_errors = 0;
                        last_enqueued_video_dts_bits_d.store(0.0f64.to_bits(), Ordering::Relaxed);
                        buffer_gate_state = media_logic::buffer_gate::GateState::Read;
                    }
                    crate::demuxer::ReadPacketOutcome::Error(e) => {
                        // Distinguido de EOF nesta sessao
                        // (docs/NETWORK-IO-PERFORMANCE.md). O AVFormatContext
                        // realmente parece entrar num estado de erro "sticky"
                        // apos uma falha de I/O — um seek (pra qualquer lugar)
                        // e o jeito testado de desempacar isso, entao mantemos
                        // o seek, mas agora tentamos retomar PERTO de onde a
                        // sessao estava (last_good_pos_sec) em vez de sempre
                        // saltar pro byte 0 — ver READ_ERROR_MAX_RESUME_ATTEMPTS
                        // sobre por que reiniciar do zero em QUALQUER soluco de
                        // rede transitorio era o comportamento anterior (achado
                        // desta sessao, confirmado com rust/protocols/src/bin/speed_test.rs).
                        consecutive_read_errors += 1;
                        if consecutive_read_errors <= READ_ERROR_MAX_RESUME_ATTEMPTS {
                            crate::log_warn!(
                                "Demuxer: erro de leitura ({e}), retomando perto de {:.1}s (tentativa {}/{})",
                                last_good_pos_sec, consecutive_read_errors, READ_ERROR_MAX_RESUME_ATTEMPTS
                            );
                            let target_ts = (last_good_pos_sec * 1_000_000.0) as i64;
                            forget_abr_level(&mut abr_buffer_filled);
                            if let Err(_e) = demuxer.input_context.seek(target_ts, ..target_ts) {
                                let _ = demuxer.input_context.seek(target_ts, ..);
                            }
                            epoch_d.fetch_add(1, Ordering::SeqCst);
                            sync_d.update_master_clock(last_good_pos_sec);
                            last_enqueued_video_dts_bits_d
                                .store(last_good_pos_sec.to_bits(), Ordering::Relaxed);
                            buffer_gate_state = media_logic::buffer_gate::GateState::Read;
                            thread::sleep(media_logic::retry_backoff::backoff_with_jitter(
                                consecutive_read_errors,
                                READ_ERROR_BACKOFF_BASE,
                                READ_ERROR_BACKOFF_CAP,
                                cheap_rand_unit(),
                            ));
                        } else {
                            crate::log_warn!(
                                "Demuxer: erro de leitura persistente apos {consecutive_read_errors} tentativas ({e}), reiniciando do inicio"
                            );
                            forget_abr_level(&mut abr_buffer_filled);
                            let _ = demuxer.input_context.seek(0, 0..1);
                            for sub in &mut inline_subtitles {
                                sub.on_seek();
                            }
                            subtitles_d.drop_unclosed_pgs_on_seek(subtitle_session_gen);
                            epoch_d.fetch_add(1, Ordering::SeqCst);
                            sync_d.reset();
                            last_good_pos_sec = 0.0;
                            consecutive_read_errors = 0;
                            last_enqueued_video_dts_bits_d
                                .store(0.0f64.to_bits(), Ordering::Relaxed);
                            buffer_gate_state = media_logic::buffer_gate::GateState::Read;
                        }
                    }
                }
            }
            for sub in &inline_subtitles {
                sub.log_summary();
            }
        });

        // Thread 2: Video Decoder
        let sync_v = sync_manager.clone();
        let video_present_pending_v = self.video_present_pending.clone();
        let late_skip_sec = media_logic::frame_timing::late_skip_sec_from_fps(video_fps);
        let speed_bits_v = self.speed_bits.clone();
        let interrupt_v = generation.interrupt_handle();
        let audio_output_v = self.audio_output.clone();
        let video_thread = thread::spawn(move || {
            if publish_thread_tids {
                VIDEO_THREAD_TID.store(unsafe { libc::gettid() }, Ordering::Relaxed);
            }
            let mut applied_speed_bits = configured_speed_bits;
            let send_codec_config = |decoder: &HwDecoder| {
                if let Some(sps) = &sps_pps {
                    let _ = decoder.decode_packet(
                        sps,
                        0,
                        2,
                        |_| true,
                        || {},
                        || *is_running_v.lock().unwrap(),
                    );
                }
            };
            send_codec_config(&video_decoder);

            let mut current_epoch: u64 = 0;
            let mut preroll = media_logic::preroll::PrerollState::idle();
            preroll.begin();
            let mut catchup_packets: u32 = 0;
            // Marca troca de epoca (seek) pra detectar fila de video vazia logo em seguida (rede lenta).
            let mut last_epoch_change_at: Option<std::time::Instant> = None;
            let mut recovery = media_logic::decoder_recovery::DecoderRecovery::default();
            let mut next_decoder = Some(video_decoder);
            while let Some(video_decoder) = next_decoder.take() {
                // Frames que o MediaCodec ja decodificou mas ainda NAO foram
                // liberados/mostrados — seguram lugar no proprio pool de
                // buffers de saida do codec (nao sao copias). Existir isto e o
                // que permite continuar alimentando o proximo pacote de
                // entrada (abaixo) em vez de ficar preso num sleep unico
                // esperando a hora de mostrar o frame anterior — o sleep de
                // sincronismo (passo 2) agora so espera em fatias curtas
                // (PRESENT_WAIT_SLICE), voltando sempre pro passo de
                // alimentar entrada/drenar mais saida. Sempre tratada em
                // ordem FIFO, igual a ordem de apresentacao que o proprio
                // MediaCodec ja garante.
                let mut pending: std::collections::VecDeque<
                    ndk::media::media_codec::OutputBuffer<'_>,
                > = std::collections::VecDeque::new();
                const PRESENT_WAIT_SLICE: std::time::Duration =
                    std::time::Duration::from_millis(10);

                // Libera (mostrando ou descartando) o frame mais antigo
                // pendente, atualizando a mesma telemetria (av_drift_ms,
                // acquire_latest_buffer) que o caminho antigo atualizava
                // inline no sync_callback.
                macro_rules! release_pending_front {
                    ($render:expr) => {
                        if let Some(buf) = pending.pop_front() {
                            let pts_sec = buf.info().presentation_time_us() as f64 / 1_000_000.0;
                            let _ = video_decoder.release_output(buf, $render);
                            if $render {
                                if let Ok(mut tex) = texture_output_clone.lock() {
                                    let _ = tex.acquire_latest_buffer();
                                }
                            }
                            let master_clock = sync_v.get_master_clock();
                            let inst_drift_ms = ((master_clock - pts_sec) * 1000.0)
                                .clamp(i32::MIN as f64, i32::MAX as f64);
                            let prev_drift_ms = f32::from_bits(av_drift_v.load(Ordering::Relaxed));
                            let smoothed_drift_ms =
                                media_logic::sync::av_drift_ema_ms(prev_drift_ms, inst_drift_ms);
                            av_drift_v.store(smoothed_drift_ms.to_bits(), Ordering::Relaxed);
                        }
                    };
                }

                let mut failure: Option<(media_logic::decoder_recovery::RecoveryAction, String)> =
                    None;
                loop {
                    if !*is_running_v.lock().unwrap() {
                        break;
                    }

                    // Detecção e reset imediato de época: ao sofrer seek, epoch_v é incrementado.
                    // Resetar imediatamente no topo do loop garante que:
                    // 1) pending.clear() elimina frames decodificados velhos (ex.: PTS 60s) que,
                    //    em seeks para trás, causariam atraso positivo (+50s) no decide_frame_action
                    //    e livelock permanente (evitando que o passo 3 de leitura nunca fosse atingido).
                    // 2) video_decoder.flush() descarta buffers em trânsito no hardware MediaCodec.
                    // 3) preroll.begin() ativa awaiting_landing, permitindo que a thread continue
                    //    e pouse mesmo com o playback pausado (!is_playing_v).
                    let latest_epoch = epoch_v.load(Ordering::SeqCst);
                    if latest_epoch != current_epoch {
                        current_epoch = latest_epoch;
                        let _ = video_decoder.flush();
                        pending.clear();
                        preroll.begin();
                        last_epoch_change_at = Some(std::time::Instant::now());
                    }

                    let speed_bits = speed_bits_v.load(Ordering::Relaxed);
                    if speed_bits != applied_speed_bits {
                        applied_speed_bits = speed_bits;
                        let speed = f32::from_bits(speed_bits);
                        if let Some(rate) = media_logic::codec::operating_rate(decoder_fps, speed) {
                            match video_decoder.set_operating_rate(rate) {
                                Ok(()) => crate::log_info!(
                                    "decoder operating-rate={rate:.2} (speed {speed:.2}x)"
                                ),
                                Err(e) => crate::log_warn!("decoder operating-rate={rate:.2}: {e}"),
                            }
                        }
                    }

                    if !*is_playing_v.lock().unwrap() && !preroll.is_awaiting_landing() {
                        std::thread::sleep(std::time::Duration::from_millis(50));
                        continue;
                    }

                    // 1. Drena tudo que o MediaCodec ja tiver pronto na saida,
                    //    sem liberar nada ainda (try_dequeue_output nao
                    //    bloqueia; para sozinho quando nao ha mais nada pronto
                    //    agora — o teto de profundidade vem so do pool de
                    //    buffers de saida do proprio hardware).
                    loop {
                        match video_decoder.try_dequeue_output() {
                            Ok(Some(buf)) => {
                                recovery.on_success();
                                pending.push_back(buf);
                            }
                            Ok(None) => break,
                            Err(e) => {
                                failure = escalate_decoder_error(&mut recovery, e);
                                break;
                            }
                        }
                    }
                    if failure.is_some() {
                        break;
                    }
                    video_present_pending_v.store(pending.len() as u32, Ordering::Relaxed);

                    // 2. Decide o que fazer com o frame mais antigo pendente
                    let mut should_feed_input = pending.len() < 2;
                    if let Some(front) = pending.front() {
                        let pts_sec = front.info().presentation_time_us() as f64 / 1_000_000.0;
                        let is_landing = preroll.is_awaiting_landing();
                        let master_clock = sync_v.get_master_clock();
                        match media_logic::frame_timing::decide_frame_action(
                            pts_sec,
                            master_clock,
                            is_landing,
                            late_skip_sec,
                        ) {
                            media_logic::frame_timing::FrameAction::WaitThenRender(d) => {
                                if d <= std::time::Duration::from_millis(15) {
                                    std::thread::sleep(d);
                                    release_pending_front!(true);
                                    should_feed_input = false;
                                } else {
                                    std::thread::sleep(PRESENT_WAIT_SLICE);
                                }
                            }
                            media_logic::frame_timing::FrameAction::Land => {
                                preroll.take_landing();
                                sync_v.update_master_clock(pts_sec);
                                release_pending_front!(true);
                                should_feed_input = false;
                            }
                            media_logic::frame_timing::FrameAction::RenderNow => {
                                release_pending_front!(true);
                                should_feed_input = false;
                            }
                            media_logic::frame_timing::FrameAction::Drop => {
                                release_pending_front!(false);
                                should_feed_input = false;
                            }
                        }
                    }

                    // Se acabamos de renderizar/descartar ou se já temos frames
                    // decodificados suficientes em fila (>= 2), voltamos imediatamente
                    // ao passo 1 para manter o ritmo de apresentação estável e pontual.
                    if !should_feed_input && !pending.is_empty() {
                        continue;
                    }

                    // 3. Alimenta o proximo pacote de entrada — timeout curto (2ms)
                    //    se ja ha algo pendente aguardando a hora certa, pra
                    //    voltar logo ao passo 2; timeout normal (50ms) se nao
                    //    ha nada pendente (nada a perder esperando mais).
                    let recv_timeout = if pending.is_empty() {
                        std::time::Duration::from_millis(50)
                    } else {
                        std::time::Duration::from_millis(2)
                    };
                    match video_rx.recv_timeout(recv_timeout) {
                        Ok(tagged) => {
                            // Descontado incondicionalmente, mesmo se o pacote for de
                            // uma epoca velha e descartado logo abaixo — ele saiu
                            // fisicamente do canal de qualquer jeito, entao o gate de
                            // buffer (rodando na thread de demux) precisa saber.
                            let packet_len =
                                tagged.packet.data().map(|d| d.len()).unwrap_or(0) as u64;
                            saturating_sub_u64(&video_bytes_queued_v, packet_len);
                            if tagged.epoch < current_epoch {
                                continue;
                            }
                            if tagged.epoch > current_epoch {
                                current_epoch = tagged.epoch;
                                let _ = video_decoder.flush();
                                // Pos-flush, qualquer OutputBuffer ainda pendente
                                // aponta pra um indice que o MediaCodec ja
                                // invalidou/reclamou internamente — descartar SEM
                                // chamar release_output neles (seria usar um
                                // handle morto; flush() ja cuida de liberar esses
                                // slots do lado do codec).
                                pending.clear();
                                preroll.begin();
                                last_epoch_change_at = Some(std::time::Instant::now());
                            }
                            let packet = tagged.packet;
                            if !recovery.accept_packet(packet.is_key()) {
                                continue;
                            }

                            let was_active = preroll.is_active();
                            if was_active {
                                catchup_packets += 1;
                            }

                            let pts = packet.pts().unwrap_or(0);
                            let pts_sec = pts as f64 * video_time_base;
                            let lag = sync_v.get_master_clock() - pts_sec;
                            if !was_active && lag > CATCH_UP_SKIP_THRESHOLD_SEC && packet.is_key() {
                                crate::log_info!(
                                    "Video catch-up: retomando decode na keyframe (lag era {lag:.2}s)"
                                );
                            }
                            if preroll.should_skip_packet(
                                packet.is_key(),
                                lag,
                                CATCH_UP_SKIP_THRESHOLD_SEC,
                            ) {
                                continue;
                            }

                            if let Some(data) = packet.data() {
                                let frame_data = if video_is_nal_based {
                                    crate::nal::convert_avcc_to_annexb(data)
                                } else {
                                    data.to_vec()
                                };
                                // MediaCodec espera presentationTimeUs expressamente em MICROSSEGUNDOS (us).
                                // Em conteineres como Matroska (MKV), video_time_base e 1/1000 (ms).
                                // Converter pts para microssegundos reais evita que drivers como Qualcomm C2
                                // interpretem o delta de ~42ms como 42us e superestimem o framerate para 23809 fps.
                                let pts_us = (pts_sec * 1_000_000.0).max(0.0) as i64;
                                let fed = video_decoder.feed_input(
                                    &frame_data,
                                    pts_us,
                                    0,
                                    // Sob pressão (entrada cheia porque estamos
                                    // segurando saída pendente demais): só alivia
                                    // descartando se houver excesso de buffers retidos (>= 4).
                                    // Durante operação normal com fila curta, NUNCA
                                    // ejeta frames prematuramente na tela fora da ordem do PTS.
                                    || {
                                        if pending.len() >= 4 {
                                            release_pending_front!(false);
                                        }
                                    },
                                    || *is_running_v.lock().unwrap(),
                                );
                                match fed {
                                    Ok(()) => recovery.on_success(),
                                    Err(e) => {
                                        failure = escalate_decoder_error(&mut recovery, e);
                                        if failure.is_some() {
                                            break;
                                        }
                                    }
                                }
                                if was_active && !preroll.is_active() {
                                    if let Some(start) = seek_started_at_v.lock().unwrap().take() {
                                        let ms =
                                            start.elapsed().as_millis().min(u128::from(u32::MAX))
                                                as u32;
                                        seek_latency_v.store(ms, Ordering::Relaxed);
                                        crate::log_info!(
                                            "seek: landing={ms}ms catchup_packets={catchup_packets}"
                                        );
                                    }
                                    catchup_packets = 0;
                                }
                            }
                        }
                        Err(crossbeam_channel::RecvTimeoutError::Timeout) => {
                            if let Some(t) = last_epoch_change_at {
                                if t.elapsed() < std::time::Duration::from_secs(3) {
                                    crate::log_warn!(
                                        "seek: fila de video vazia {}ms apos epoca mudar",
                                        t.elapsed().as_millis()
                                    );
                                }
                            }
                        }
                        Err(crossbeam_channel::RecvTimeoutError::Disconnected) => {}
                    }
                }

                drop(pending);
                let Some((action, error)) = failure else {
                    break;
                };
                let error = match action {
                    media_logic::decoder_recovery::RecoveryAction::Reload { attempt } => {
                        crate::log_warn!(
                            "decoder reload {attempt}/{}: {error}",
                            media_logic::decoder_recovery::MAX_RELOADS_PER_SESSION
                        );
                        let metrics = video_decoder.metrics();
                        // The old codec has to let go of the ImageReader surface before the new
                        // one connects to it.
                        drop(video_decoder);
                        match HwDecoder::new_configured_and_started(
                            mime,
                            &format_spec.media_format(),
                            window.as_ref(),
                        ) {
                            Ok(mut decoder) => {
                                decoder.adopt_metrics(metrics);
                                send_codec_config(&decoder);
                                // The new codec starts at the original format's operating rate.
                                applied_speed_bits = configured_speed_bits;
                                next_decoder = Some(decoder);
                                continue;
                            }
                            Err(e) => format!("{error}; reload failed: {e}"),
                        }
                    }
                    _ => error,
                };
                crate::log_error!("decoder failed, stopping playback: {error}");
                // VRActivity matches this prefix to show a localized message.
                crate::log::report_playback_error(format!("Video decoder failed: {error}"));
                // Only the video thread leaving would end the demux thread while the clock and the
                // audio output kept playing over a frozen frame, so the whole session stops.
                // Stopped before paused: a play from now on finds `needs_reload` true.
                interrupt_v.trigger_stop();
                *is_running_v.lock().unwrap() = false;
                *is_playing_v.lock().unwrap() = false;
                sync_v.pause();
                if let Ok(mut ao) = audio_output_v.lock() {
                    if let Some(audio) = ao.as_mut() {
                        let _ = audio.pause();
                    }
                }
            }
        });

        // Thread 3: Audio Decoder
        let sync_a = sync_manager.clone();
        let speed_bits_a = self.speed_bits.clone();
        let audio_output_for_thread = audio_output_clone.clone();
        let reopen_requested_a = reopen_requested.clone();

        let mut audio_sender = None;
        if let Ok(out_guard) = audio_output_clone.lock() {
            if let Some(out) = out_guard.as_ref() {
                audio_sender = Some(out.get_sender());
            }
        }

        let audio_thread = thread::spawn(move || {
            if publish_thread_tids {
                AUDIO_THREAD_TID.store(unsafe { libc::gettid() }, Ordering::Relaxed);
            }
            let mut current_epoch: u64 = 0;
            let mut applied_speed = 1.0f32;
            let mut last_good_audio_pts: i64 = 0;
            let mut reopen_failed = false;
            let layout = audio_decoder
                .as_ref()
                .map(|ad| ad.channel_layout())
                .unwrap_or(media_logic::spatial_audio::AudioChannelLayout::Stereo);
            let mut spatial_processor =
                media_logic::spatial_audio::SpatialAudioProcessor::new(layout, 48000.0);
            let mut binaural_buffer = Vec::with_capacity(4096);

            // Reconstruir o resampler descarta o historico interno do filtro
            // FIR, o que gera um pequeno estalo/transiente a cada troca. O
            // slider de velocidade dispara onProgressChanged (e portanto
            // set_speed) dezenas de vezes por segundo enquanto o usuario
            // arrasta — sem essa espera minima entre reconstrucoes, isso
            // vira uma sequencia de estalos que soa como chiado/estatica.
            let mut last_speed_change = std::time::Instant::now()
                .checked_sub(std::time::Duration::from_secs(1))
                .unwrap_or_else(std::time::Instant::now);
            const MIN_SPEED_CHANGE_INTERVAL: std::time::Duration =
                std::time::Duration::from_millis(200);

            loop {
                if !*is_running_a.lock().unwrap() {
                    break;
                }

                if !reopen_failed && reopen_requested_a.swap(false, Ordering::SeqCst) {
                    // Libera a saida antiga antes de abrir a nova para nao concorrer por
                    // endpoints exclusivos de hardware (AAudio Exclusive / MMAP).
                    audio_sender = None;
                    let old_volume = if let Ok(mut out_guard) = audio_output_for_thread.lock() {
                        if let Some(mut old_out) = out_guard.take() {
                            let vol = old_out.get_volume();
                            let _ = old_out.stop();
                            vol
                        } else {
                            1.0
                        }
                    } else {
                        1.0
                    };

                    match AudioOutput::new(reopen_requested_a.clone()) {
                        Ok(mut new_out) => {
                            new_out.set_volume(old_volume);

                            let is_playing = *is_playing_a.lock().unwrap();
                            // Um novo stream Oboe nasce no estado Open/Stopped.
                            // So chamamos start() se o playback estiver ativo; chamar pause()
                            // em stream que nunca iniciou retorna ErrorInvalidState no AAudio.
                            // Se pausado, o stream permanece aberto e pronto para play().
                            let start_res = if is_playing { new_out.start() } else { Ok(()) };

                            if let Err(e) = start_res {
                                reopen_failed = true;
                                crate::log_error!("Failed to start reopened audio stream: {:?}", e);
                                crate::log::report_playback_error(format!(
                                    "Failed to start audio stream: {:?}",
                                    e
                                ));
                                if let Ok(mut out_guard) = audio_output_for_thread.lock() {
                                    *out_guard = None;
                                }
                            } else {
                                audio_sender = Some(new_out.get_sender());
                                let pts_sec = last_good_audio_pts as f64 * audio_time_base;
                                sync_a.reset_to(pts_sec);
                                if let Ok(mut out_guard) = audio_output_for_thread.lock() {
                                    *out_guard = Some(new_out);
                                }
                                crate::log_info!("audio output reopened");
                            }
                        }
                        Err(e) => {
                            reopen_failed = true;
                            crate::log_error!("Failed to reopen audio output: {:?}", e);
                            crate::log::report_playback_error(format!(
                                "Failed to reopen audio output: {:?}",
                                e
                            ));
                            if let Ok(mut out_guard) = audio_output_for_thread.lock() {
                                *out_guard = None;
                            }
                        }
                    }
                }

                // Verificação de época no topo do loop: garante flush imediato do decoder
                // e da saída de áudio Oboe mesmo se o reprodutor estiver pausado.
                let latest_epoch = epoch_a.load(Ordering::SeqCst);
                if latest_epoch != current_epoch {
                    current_epoch = latest_epoch;
                    last_good_audio_pts = 0;
                    if let Some(ref mut ad) = audio_decoder {
                        ad.flush();
                    }
                    if let Ok(out_guard) = audio_output_for_thread.lock() {
                        if let Some(out) = out_guard.as_ref() {
                            out.flush();
                        }
                    }
                }

                if !*is_playing_a.lock().unwrap() {
                    std::thread::sleep(std::time::Duration::from_millis(50));
                    continue;
                }

                if let Ok(tagged) = audio_rx.recv_timeout(std::time::Duration::from_millis(50)) {
                    let packet_len = tagged.packet.data().map(|d| d.len()).unwrap_or(0) as u64;
                    saturating_sub_u64(&audio_bytes_queued_a, packet_len);
                    if tagged.epoch < current_epoch {
                        continue;
                    }
                    if tagged.epoch > current_epoch {
                        current_epoch = tagged.epoch;
                        last_good_audio_pts = 0;
                        if let Some(ref mut ad) = audio_decoder {
                            ad.flush();
                        }
                        if let Ok(out_guard) = audio_output_for_thread.lock() {
                            if let Some(out) = out_guard.as_ref() {
                                out.flush();
                            }
                        }
                    }
                    let packet = tagged.packet;

                    if let Some(ref mut ad) = audio_decoder {
                        let desired_speed = f32::from_bits(speed_bits_a.load(Ordering::Relaxed));
                        if (desired_speed - applied_speed).abs() > 0.01
                            && last_speed_change.elapsed() >= MIN_SPEED_CHANGE_INTERVAL
                        {
                            if ad.set_speed(desired_speed).is_ok() {
                                applied_speed = desired_speed;
                                last_speed_change = std::time::Instant::now();
                            }
                        }

                        if let Ok(samples) = ad.decode(&packet) {
                            if !samples.is_empty() {
                                let pts = packet
                                    .pts()
                                    .or_else(|| packet.dts())
                                    .unwrap_or(last_good_audio_pts);
                                last_good_audio_pts = pts;
                                let pts_sec = pts as f64 * audio_time_base;

                                // Compensação de latência do buffer de áudio:
                                // O buffer do AudioOutput (bounded 48000 amostras) retém até 0,5s
                                // de som à frente. Subtraímos essa profundidade de fila para que o
                                // master_clock reflita o som que está efetivamente saindo nos fones agora.
                                let queued_samples =
                                    audio_sender.as_ref().map(|s| s.len()).unwrap_or(0);
                                let acoustic_pts = media_logic::sync::acoustic_audio_pts(
                                    pts_sec,
                                    queued_samples,
                                    48000,
                                    2,
                                    applied_speed as f64,
                                );
                                sync_a.update_audio_pts(acoustic_pts);

                                let head_rot =
                                    media_logic::spatial_audio::get_global_head_orientation();
                                let spatial_mode =
                                    media_logic::spatial_audio::get_global_spatial_mode();
                                let head_tracking =
                                    media_logic::spatial_audio::get_global_head_tracking_enabled();

                                spatial_processor.set_mode(spatial_mode);
                                spatial_processor.set_head_tracking_enabled(head_tracking);
                                spatial_processor.process(&samples, head_rot, &mut binaural_buffer);

                                if let Some(sender) = &audio_sender {
                                    for &sample in &binaural_buffer {
                                        if !try_send_sample_until_stopped(
                                            sender,
                                            sample,
                                            &is_running_a,
                                            &reopen_requested_a,
                                        ) {
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        });

        self.session = Some(PlaybackSession {
            generation,
            reopen_requested,
            demux_thread: Some(demux_thread),
            video_thread: Some(video_thread),
            audio_thread: Some(audio_thread),
            command_tx,
            _live: LivePlaybackSession::new(),
        });

        // External sidecar files are small and stay synchronous; embedded tracks are
        // already selected above and decoded inline by demux_thread (#306).
        if let Some(idx) = external_subtitle_to_load {
            self.load_subtitle_track(idx);
        }

        Ok(())
    }

    /// Aplica play/pause tanto ao estado das threads de decodificacao
    /// quanto ao SyncManager e ao stream de audio (Oboe) — os tres
    /// precisam ficar em sincronia, senao o audio continua tocando
    /// sozinho enquanto o video pausa (ou vice-versa).
    fn set_playing(&mut self, playing: bool) {
        // Resuming the clock and the audio output over threads that are gone would show a frozen
        // frame as playing; such a session only restarts through `reload_stopped`.
        if playing && self.needs_reload() {
            return;
        }

        if let Some(session) = &self.session {
            session.set_playing(playing);
        }

        if playing {
            self.sync_manager.resume();
        } else {
            self.sync_manager.pause();
        }

        if let Ok(mut ao) = self.audio_output.lock() {
            if let Some(audio) = ao.as_mut() {
                if playing {
                    let _ = audio.start();
                } else {
                    let _ = audio.pause();
                }
            }
        }
    }

    pub fn play(&mut self) {
        self.set_playing(true);
    }

    /// Whether the session's threads stopped on their own after a fatal video decoder error
    /// (#179), so play cannot resume it and `reload_stopped` has to restart it. Only that path
    /// leaves a session in place with `is_running` false: `stop` takes the session out.
    pub fn needs_reload(&self) -> bool {
        self.session
            .as_ref()
            .is_some_and(|s| !s.generation.is_running())
    }

    /// Reloads the file of a session that `needs_reload` where it stopped, playing, as `seek`
    /// does once the demux thread is gone. It joins the old threads and opens the source again,
    /// so callers run it off the render and UI threads.
    pub fn reload_stopped(&mut self) -> Result<(), String> {
        let Some(path) = self.current_path.clone() else {
            return Ok(());
        };
        let position = self.sync_manager.get_master_clock();
        self.reload_same_file(&path, position)
            .map_err(|e| e.to_string())
    }

    /// Stops the session and loads the same file again at `position`, keeping the subtitle choice
    /// `stop` forgets: the picked track, or Off. The first load already auto-selected by language,
    /// so no selection now means Off or no match, and the reload does not auto-select again.
    fn reload_same_file(
        &mut self,
        path: &str,
        position: f64,
    ) -> Result<(), Box<dyn std::error::Error>> {
        let identity =
            |t: &crate::subtitle_loader::SubtitleTrackInfo| (t.source_path.clone(), t.stream_index);
        let subtitle_track = self.selected_subtitle_track;
        let selected_before = usize::try_from(subtitle_track)
            .ok()
            .and_then(|index| self.available_subtitle_tracks.get(index))
            .map(identity);
        let preferred_language = if subtitle_track < 0 {
            self.preferred_subtitle_language.take()
        } else {
            None
        };
        self.stop();
        self.selected_subtitle_track = subtitle_track;
        let loaded = self.load_at(path, position);
        if preferred_language.is_some() {
            self.preferred_subtitle_language = preferred_language;
        }
        let tracks_after: Vec<_> = self
            .available_subtitle_tracks
            .iter()
            .map(identity)
            .collect();
        let kept =
            media_logic::subtitle::selection_after_reload(selected_before.as_ref(), &tracks_after);
        // `load_at` loaded the track at the old index, which is right only when it is still the
        // same track.
        if loaded.is_ok() && kept != subtitle_track {
            match usize::try_from(kept) {
                Ok(index) => self.load_subtitle_track(index),
                Err(_) => self.subtitles.clear_selection(),
            }
        }
        self.selected_subtitle_track = kept;
        loaded
    }

    /// Estado real da sessao atual (nao um espelho otimista do lado
    /// Kotlin) — usado pela UI pra reagir a QUALQUER caminho que mude o
    /// play/pause (botao na tela, botao do controle VR, auto-pause por
    /// perda de foco), nao so o clique direto no botao. Ver
    /// get_playback_is_playing em rust/bridge/src/lib.rs.
    pub fn is_playing(&self) -> bool {
        self.session
            .as_ref()
            .map(|s| s.is_playing())
            .unwrap_or(false)
    }

    /// Volume vai de 0.0 (mudo) a 1.0 (100%); valores fora do range sao
    /// truncados. Persiste entre trocas de video (ver campo `volume`).
    pub fn set_volume(&mut self, volume: f32) {
        self.volume = media_logic::playback_params::clamp_volume(volume);
        if let Ok(ao) = self.audio_output.lock() {
            if let Some(audio) = ao.as_ref() {
                audio.set_volume(self.volume);
            }
        }
    }

    /// F4: contador cumulativo de underruns de audio (ver AudioOutput::get_underrun_count) —
    /// 0 se ainda nao ha AudioOutput (antes do primeiro load_at(), ou lock contestado).
    pub fn get_audio_underrun_count(&self) -> u64 {
        if let Ok(ao) = self.audio_output.lock() {
            if let Some(audio) = ao.as_ref() {
                return audio.get_underrun_count();
            }
        }
        0
    }

    pub fn get_volume(&self) -> f32 {
        self.volume
    }

    /// 0.5x a 2.0x. Efeito em tempo real (nao precisa de reload): a
    /// thread de audio da sessao atual detecta a mudanca e reconstroi o
    /// resampler (ver AudioDecoder::set_speed). Sem preservacao de pitch
    /// (efeito "fita acelerada/desacelerada") — time-stretching de
    /// qualidade fica fora do escopo do MVP. Para arquivos sem trilha de
    /// audio, o SyncManager usa a mesma velocidade no fallback de
    /// wall-clock, entao o video tambem acompanha corretamente.
    pub fn set_speed(&mut self, speed: f32) {
        let clamped = media_logic::playback_params::clamp_speed(speed);
        self.speed_bits.store(clamped.to_bits(), Ordering::Relaxed);
    }

    pub fn get_speed(&self) -> f32 {
        f32::from_bits(self.speed_bits.load(Ordering::Relaxed))
    }

    /// Numero de trilhas de audio do arquivo carregado atualmente (0 se
    /// nada foi carregado ainda ou o arquivo nao tem audio).
    pub fn audio_track_count(&self) -> usize {
        self.audio_track_count
    }

    pub fn get_available_audio_tracks(&self) -> &[media_logic::track_info::AudioTrackInfo] {
        &self.available_audio_tracks
    }

    pub fn get_audio_track_info(
        &self,
        index: usize,
    ) -> Option<&media_logic::track_info::AudioTrackInfo> {
        self.available_audio_tracks.get(index)
    }

    /// Indice da trilha de audio atualmente selecionada (0 se nada foi carregado,
    /// delimitado entre 0 e audio_track_count - 1).
    pub fn audio_track_index(&self) -> usize {
        media_logic::playback_params::clamp_audio_track_index(
            self.desired_audio_track,
            self.audio_track_count,
        )
    }

    /// Seleciona a trilha de audio pela posicao ordinal (0 = primeira).
    /// So tem efeito no PROXIMO load_at() — nao troca a trilha "ao vivo"
    /// no meio da reproducao (isso exigiria recriar o AudioDecoder e o
    /// AudioOutput sem interromper a sessao). Combine com seek() ou
    /// cycle_audio_track() para aplicar imediatamente.
    pub fn select_audio_track(&mut self, ordinal: usize) {
        self.desired_audio_track = ordinal;
    }

    pub fn request_audio_reopen(&self) {
        if let Some(session) = &self.session {
            session.request_audio_reopen();
        }
    }

    /// Moves to the next audio track (wrapping around) and reloads the video at the current
    /// position to apply it, through `reload_same_file` rather than `seek()`: only a reload
    /// reconfigures the AudioDecoder for the new stream.
    pub fn cycle_audio_track(&mut self) {
        if self.audio_track_count <= 1 {
            return;
        }
        self.desired_audio_track = (self.desired_audio_track + 1) % self.audio_track_count;
        let (current_position, _) = self.get_progress();
        let Some(path) = self.current_path.clone() else {
            return;
        };
        let was_playing = self.is_playing();
        // Erro descartado de proposito: cycle_audio_track() nao tem
        // caminho de reporte pro usuario (diferente de seek_video_playback,
        // ver bridge/src/playback_control.rs) — trocar de trilha e uma acao secundaria, uma
        // falha aqui nao deveria virar um erro de playback "principal".
        let _ = self.reload_same_file(&path, current_position);
        if !was_playing {
            self.pause();
        }
    }

    pub fn pause(&mut self) {
        self.set_playing(false);
    }

    pub fn on_focus_lost(&mut self) {
        if self
            .session
            .as_ref()
            .map(|s| s.is_playing())
            .unwrap_or(false)
        {
            self.auto_paused = true;
            self.pause();
        }
    }

    pub fn on_focus_gained(&mut self) {
        if self.auto_paused {
            self.auto_paused = false;
            self.play();
        }
    }

    pub fn get_current_frame(&self) -> *mut std::os::raw::c_void {
        self.get_current_frame_with_crop().0
    }

    /// The current frame and its visible area packed by
    /// `media_logic::crop::pack_crop`, read under one lock so the crop always
    /// belongs to the returned buffer.
    pub fn get_current_frame_with_crop(&self) -> (*mut std::os::raw::c_void, u64) {
        if let Ok(mut tex) = self.texture_output.lock() {
            // Tenta adquirir o frame mais recente liberado pelo MediaCodec/Surface
            // para entrega com latência zero ao render loop do OpenXR (C++).
            tex.acquire_latest_buffer();
            if let Some(buffer) = tex.current_buffer.as_ref() {
                let crop = tex.current_crop.map_or(0, media_logic::crop::pack_crop);
                return (buffer.as_ptr() as *mut std::os::raw::c_void, crop);
            }
        }
        (std::ptr::null_mut(), 0)
    }

    /// Debug (docs/DEBUGGING.md) — ver comentario em TextureOutput::frames_decoded.
    /// Conta frames APRESENTADOS (renderizados), nao frames que o MediaCodec
    /// produziu — ver get_frames_output_count() pra essa distincao.
    pub fn get_frames_decoded_count(&self) -> u64 {
        self.texture_output
            .lock()
            .map(|tex| tex.frames_decoded)
            .unwrap_or(0)
    }

    /// Debug (docs/DEBUGGING.md) — total de buffers de saida que o
    /// MediaCodec realmente desenfileirou, independente do callback de sync
    /// decidir renderizar ou descartar. Ground truth do throughput real do
    /// decoder — ver HwDecoder::metrics().
    pub fn get_frames_output_count(&self) -> u64 {
        self.frames_output
            .as_ref()
            .map(|a| a.load(Ordering::Relaxed))
            .unwrap_or(0)
    }

    /// Debug (docs/DEBUGGING.md) — frames that MediaCodec produced but were
    /// dropped at render time due to late arrival (late_skip_sec threshold).
    pub fn get_frames_dropped_count(&self) -> u64 {
        self.frames_dropped
            .as_ref()
            .map(|a| a.load(Ordering::Relaxed))
            .unwrap_or(0)
    }

    /// Debug (docs/DEBUGGING.md) — quantos pacotes de video estao
    /// bufferizados entre a thread de demux e a de decode agora. Perto de 0
    /// de forma sustentada = a thread de demux nao esta acompanhando o
    /// consumo (rede lenta ou travada); alto e estavel = normal.
    pub fn get_video_queue_depth(&self) -> u32 {
        self.video_queue
            .as_ref()
            .map(|s| s.len() as u32)
            .unwrap_or(0)
    }

    /// Debug (docs/DEBUGGING.md) — quantos frames o MediaCodec ja
    /// decodificou mas a video_thread ainda nao liberou/mostrou (ver
    /// comentario em `video_present_pending`). Pendurando perto do maximo
    /// do pool de output buffers do hardware de forma sustentada =
    /// apresentacao nao esta acompanhando o decode.
    pub fn get_video_presentation_pending(&self) -> u32 {
        self.video_present_pending.load(Ordering::Relaxed)
    }

    /// F4: espelho de get_video_queue_depth() para a fila de áudio — antes invisível de
    /// fora (só video_queue guardava o clone do Sender pra observabilidade).
    pub fn get_audio_queue_depth(&self) -> u32 {
        self.audio_queue
            .as_ref()
            .map(|s| s.len() as u32)
            .unwrap_or(0)
    }

    /// "Buffer estilo YouTube" — segundos de vídeo já enfileirados à frente
    /// do ponteiro de reprodução real (relógio mestre do `SyncManager`), a
    /// mesma grandeza que o `buffer_gate` usa internamente pra decidir
    /// quando parar de ler. Exposto pra alimentar o indicador visual
    /// (`secondaryProgress` do `SeekBar`, ver `VRControlsPresentation.kt`) —
    /// 0.0 antes do primeiro `load_at()` ou logo após um seek, até o
    /// primeiro pacote pousar.
    pub fn get_buffered_ahead_sec(&self) -> f32 {
        media_logic::buffer_gate::buffered_seconds(
            f64::from_bits(self.last_enqueued_video_dts_bits.load(Ordering::Relaxed)),
            self.sync_manager.get_master_clock(),
        ) as f32
    }

    /// F4: contador de erros de decode (ver HwDecoder::decode_packet) — por sessão, 0 antes
    /// do primeiro load_at().
    pub fn get_decode_error_count(&self) -> u64 {
        self.decode_errors
            .as_ref()
            .map(|c| c.load(Ordering::Relaxed))
            .unwrap_or(0)
    }

    /// F4: contador de pacotes corrompidos descartados pelo demuxer (ver Demuxer::read_packet)
    /// — por sessão, 0 antes do primeiro load_at().
    pub fn get_demux_corrupt_packet_count(&self) -> u64 {
        self.demux_corrupt_packets
            .as_ref()
            .map(|c| c.load(Ordering::Relaxed))
            .unwrap_or(0)
    }

    /// Debug (docs/DEBUGGING.md) — bytes recebidos da rede pelo
    /// PrefetchReader da fonte atual, soma cumulativa. 0 para arquivo local
    /// ou `http://` puro (sem PrefetchReader envolvido). O C++ amostra isto
    /// ao longo do tempo e calcula MiB/s, mesmo padrao de decFps.
    pub fn get_network_bytes_read(&self) -> u64 {
        self.network_stats
            .as_ref()
            .map(|s| s.bytes_fetched.load(Ordering::Relaxed))
            .unwrap_or(0)
    }

    /// Debug (docs/DEBUGGING.md) — duracao do ULTIMO fetch de bloco completo
    /// do PrefetchReader, em ms. Diferencia throughput ESTAVEL (todo bloco de
    /// 12MB leva ~o mesmo tempo) de throughput em MEDIA baixa por causa de
    /// stalls/retries pontuais (alguns blocos rapidos, outros muito lentos) —
    /// ver docs/NETWORK-IO-PERFORMANCE.md.
    pub fn get_network_last_block_fetch_ms(&self) -> f32 {
        self.network_stats
            .as_ref()
            .map(|s| s.last_fetch_us.load(Ordering::Relaxed) as f32 / 1000.0)
            .unwrap_or(0.0)
    }

    /// Debug (docs/DEBUGGING.md) — link throughput of the last fetched block in MiB/s
    /// (see PrefetchStats::last_block_mibs); 0 without a PrefetchReader.
    pub fn get_network_last_block_mibs(&self) -> f32 {
        self.network_stats
            .as_ref()
            .map(|s| s.last_block_mibs())
            .unwrap_or(0.0)
    }

    /// Debug (docs/DEBUGGING.md) — quantos blocos foram buscados com sucesso
    /// (falhas ficam em fetch_failures) e quantos desses foram descartados por um seek real
    /// antes de serem consumidos. Alto `discarded` relativo a `fetched`
    /// durante playback estavel (nao logo apos abrir o arquivo) indica
    /// acesso menos sequencial do que o esperado.
    pub fn get_network_blocks_fetched(&self) -> u64 {
        self.network_stats
            .as_ref()
            .map(|s| s.blocks_fetched.load(Ordering::Relaxed))
            .unwrap_or(0)
    }

    pub fn get_network_blocks_discarded(&self) -> u64 {
        self.network_stats
            .as_ref()
            .map(|s| s.blocks_discarded.load(Ordering::Relaxed))
            .unwrap_or(0)
    }

    /// F4: falhas de fetch do PrefetchReader (io::Error do RangeSource) — antes so logadas.
    pub fn get_network_fetch_failures(&self) -> u64 {
        self.network_stats
            .as_ref()
            .map(|s| s.fetch_failures.load(Ordering::Relaxed))
            .unwrap_or(0)
    }

    /// F4: blocos especulativos consecutivos desde o ultimo seek nao-sequencial — alto = leitura
    /// sequencial confirmada, 0 = acabou de sofrer um seek (ver PrefetchReader::sequential_streak).
    pub fn get_network_sequential_streak(&self) -> u32 {
        self.network_stats
            .as_ref()
            .map(|s| s.sequential_streak.load(Ordering::Relaxed))
            .unwrap_or(0)
    }

    /// F4: 1 se o read-ahead especulativo esta suspenso por throttle termico (T14.1/T14.2), 0
    /// caso contrario ou antes do primeiro load_at().
    pub fn get_network_throttled(&self) -> u32 {
        self.network_stats
            .as_ref()
            .map(|s| s.throttled.load(Ordering::Relaxed))
            .unwrap_or(0)
    }

    // Duracao do ultimo seek concluido (pedido -> pre-roll terminou), em ms. 0 antes do primeiro.
    pub fn get_last_seek_latency_ms(&self) -> u32 {
        self.seek_latency_ms.load(Ordering::Relaxed)
    }

    /// F4: fases do load_at() — ver comentario no campo. Todos 0 antes do primeiro load_at().
    pub fn get_load_phase_demux_open_ms(&self) -> u32 {
        self.load_phase_demux_open_ms.load(Ordering::Relaxed)
    }

    pub fn get_load_phase_decoder_ready_ms(&self) -> u32 {
        self.load_phase_decoder_ready_ms.load(Ordering::Relaxed)
    }

    pub fn get_load_phase_audio_ready_ms(&self) -> u32 {
        self.load_phase_audio_ready_ms.load(Ordering::Relaxed)
    }

    // Smoothed A/V drift (master_clock - video_pts, EMA with α = 0.1) of released frames, in ms.
    pub fn get_last_av_drift_ms(&self) -> f32 {
        f32::from_bits(self.av_drift_ms.load(Ordering::Relaxed))
    }

    pub fn toggle_play_pause(&mut self) {
        let currently_playing = self
            .session
            .as_ref()
            .map(|s| s.is_playing())
            .unwrap_or(false);
        let new_state = !currently_playing;
        self.set_playing(new_state);

        crate::log_info!(
            "{}",
            if new_state {
                "Resumed playback"
            } else {
                "Paused playback"
            }
        );
    }

    /// Para a geracao atual de threads e espera (join) elas
    /// terminarem de verdade antes de retornar — garante que um
    /// load_at() subsequente (ex: seek()) nunca rode concorrentemente
    /// com threads de uma geracao anterior.
    pub fn stop(&mut self) {
        self.subtitles.clear_session();
        if let Some(session) = self.session.take() {
            session.stop_and_join();
        }
        self.sync_manager.pause();

        let mut audio_output = self.audio_output.lock().unwrap();
        if let Some(mut output) = audio_output.take() {
            let _ = output.stop();
        }

        if let Ok(mut tex) = self.texture_output.lock() {
            tex.clear();
        }
        self.duration = 0.0;
        self.current_path = None;
        self.auto_paused = false;
        self.available_audio_tracks.clear();
        self.audio_track_count = 0;
        self.available_subtitle_tracks.clear();
        self.selected_subtitle_track = -1;
    }

    pub fn get_progress(&self) -> (f64, f64) {
        (self.sync_manager.get_master_clock(), self.duration)
    }

    pub fn detected_screen_mode(&self) -> u32 {
        self.detected_screen_mode
    }

    pub fn initial_pose(&self) -> Option<media_logic::format3d::ProjectionPose> {
        self.initial_pose
    }

    /// Sample aspect ratio (numerator, denominator) of the current video; (1, 1) when unknown
    /// or before the first load_at().
    pub fn video_sar(&self) -> (u32, u32) {
        self.video_sar
    }

    /// T-HDR: transfer characteristic do video atual (PQ/HLG/SDR, ver
    /// media_logic::color) — consumida pelo C++ (bridge) pra escolher o
    /// tonemap Vulkan certo. SDR antes do primeiro load_at().
    pub fn hdr_transfer(&self) -> media_logic::color::TransferFunction {
        self.hdr_transfer
    }

    /// Taxa de quadros (fps) média do stream de vídeo, lida em load_at() do container.
    pub fn video_fps(&self) -> f32 {
        self.video_fps
    }

    pub fn set_subtitle_track(&mut self, track: i32) {
        self.selected_subtitle_track = track;
        if track < 0 || (track as usize) >= self.available_subtitle_tracks.len() {
            self.subtitles.clear_selection();
        } else {
            self.load_subtitle_track(track as usize);
        }
    }

    pub fn get_subtitle_track(&self) -> i32 {
        self.selected_subtitle_track
    }

    pub fn set_subtitle_offset_ms(&mut self, offset_ms: i64) {
        self.subtitle_offset_ms = offset_ms;
    }

    pub fn get_subtitle_offset_ms(&self) -> i64 {
        self.subtitle_offset_ms
    }

    pub fn get_subtitle_track_count(&self) -> usize {
        self.available_subtitle_tracks.len()
    }

    pub fn get_subtitle_track_info(
        &self,
        index: usize,
    ) -> Option<&crate::subtitle_loader::SubtitleTrackInfo> {
        self.available_subtitle_tracks.get(index)
    }

    pub fn load_external_subtitle(&mut self, path: &str) -> Result<u32, String> {
        let loaded = crate::subtitle_loader::load_subtitle_from_path(path)?;
        let count = loaded.cue_count() as u32;
        self.subtitles.set_external(loaded);
        let idx = self.available_subtitle_tracks.len();
        let file_name = std::path::Path::new(path)
            .file_name()
            .map(|f| f.to_string_lossy().to_string())
            .unwrap_or_else(|| "External".into());
        let lang = media_logic::track_info::parse_subtitle_file_suffix(&file_name)
            .map(|info| info.tag)
            .unwrap_or_default();
        self.available_subtitle_tracks
            .push(crate::subtitle_loader::SubtitleTrackInfo {
                title: file_name,
                language: lang,
                is_external: true,
                source_path: Some(path.to_string()),
                stream_index: None,
            });
        self.selected_subtitle_track = idx as i32;
        Ok(count)
    }

    pub fn set_preferred_subtitle_language(&mut self, lang: &str) {
        let lang = lang.trim();
        self.preferred_subtitle_language = if lang.is_empty() {
            None
        } else {
            Some(lang.to_string())
        };
    }

    fn load_subtitle_track(&mut self, idx: usize) {
        let (is_external, source_path, stream_index) = match self.available_subtitle_tracks.get(idx)
        {
            Some(t) => (t.is_external, t.source_path.clone(), t.stream_index),
            None => return,
        };

        if is_external {
            let Some(path) = source_path else { return };
            match crate::subtitle_loader::load_subtitle_from_path(&path) {
                Ok(loaded) => self.subtitles.set_external(loaded),
                Err(e) => {
                    crate::log_info!("load_subtitle_track: external track failed: {e}");
                    self.subtitles.clear_selection();
                }
            }
        } else if let Some(stream_index) = stream_index {
            // Embedded tracks are decoded inline by demux_thread; switching simply points
            // the store at that stream's cached buffer with zero extra network I/O (#306).
            self.subtitles.select_embedded_stream(stream_index);
        }
    }

    pub fn get_active_subtitle_text(&self) -> Option<String> {
        let current_pts_sec = self.sync_manager.get_master_clock();
        let current_pts_ms = (current_pts_sec * 1000.0) as i64;
        self.subtitles
            .active_text(current_pts_ms, self.subtitle_offset_ms)
    }

    pub fn with_active_pgs<R>(
        &self,
        f: impl FnOnce(&media_logic::subtitle_pgs::PgsSubtitle) -> R,
    ) -> Option<R> {
        let current_pts_sec = self.sync_manager.get_master_clock();
        let current_pts_ms = (current_pts_sec * 1000.0) as i64;
        self.subtitles
            .with_active_pgs(current_pts_ms, self.subtitle_offset_ms, f)
    }

    pub fn with_active_ass_event<R>(
        &self,
        f: impl FnOnce(
            &media_logic::subtitle_ass::AssEvent,
            &media_logic::subtitle_ass::AssScriptInfo,
        ) -> R,
    ) -> Option<R> {
        let current_pts_sec = self.sync_manager.get_master_clock();
        let current_pts_ms = (current_pts_sec * 1000.0) as i64;
        self.subtitles
            .with_active_ass_event(current_pts_ms, self.subtitle_offset_ms, f)
    }
}
