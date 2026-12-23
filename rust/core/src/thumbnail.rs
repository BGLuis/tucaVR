use ffmpeg::format::Pixel;
use ffmpeg::software::scaling::{context::Context as ScalingContext, flag::Flags};
use ffmpeg_next as ffmpeg;
use std::collections::HashMap;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{LazyLock, Mutex};

use crate::decoder::{HwDecoder, RawFrame};
use crate::demuxer::{Demuxer, ReadPacketOutcome};
use media_logic::cancel_registry::{CancelGuard, CancelRegistry};
use media_logic::format3d::Format3D;
use media_logic::session::InterruptHandle;
use media_logic::thumbnail_seek;
use ndk::media::media_format::MediaFormat;

// generate_strip()/generate_strip_hw() sao chamadas SINCRONAS e bloqueantes
// que rodam por minutos num arquivo grande (uma decodificacao por posicao da
// trilha inteira) — o cancelamento cooperativo do Kotlin (Job.cancel()) nao
// interrompe uma chamada JNI ja em andamento, entao o cancelamento real
// precisa ser um flag do lado Rust checado a cada posicao. Ver
// `cancel_strip_generation`/`bridge::cancel_thumbnail_strip_generation`.
static STRIP_CANCELLED: AtomicBool = AtomicBool::new(false);

pub fn cancel_strip_generation() {
    STRIP_CANCELLED.store(true, Ordering::Relaxed);
}

// Per-token cancellation of the listing thumbnails, so a video scrolled past stops downloading and
// decoding (see `media_logic::cancel_registry`).
static THUMBNAIL_CANCELS: LazyLock<CancelRegistry> =
    LazyLock::new(|| CancelRegistry::new(std::time::Duration::from_secs(60)));

pub fn cancel_thumbnail_generation(token: u64) {
    THUMBNAIL_CANCELS.cancel(token);
}

pub struct ThumbnailImage {
    /// Pixels RGBA8 empacotados, `width * height * 4` bytes, sem padding de
    /// linha (o padding de linesize do frame decodificado ja foi descartado
    /// linha a linha — ver `generate` abaixo).
    pub rgba: Vec<u8>,
    pub width: u32,
    pub height: u32,
}

// Limite de pacotes de video tentados antes de desistir: um arquivo
// corrompido ou sem keyframe alcancavel nao pode travar isto indefinidamente
// — esta e uma chamada SINCRONA, uma por item de video visivel na listagem
// de rede (ver VideoMetadataReader/NetworkThumbnailGenerator do lado
// Kotlin).
const MAX_PACKETS_TRIED: u32 = 500;

/// Detector barato de frame "inutil" (preto ou quase): amostra 1 a cada 8
/// pixels (nao o buffer inteiro) e compara a luminancia media contra um
/// limiar bem escuro. So usado por `generate()` (o thumbnail "de vitrine",
/// que deve representar o conteudo) — `generate_strip()` NAO usa isto, um
/// frame preto no MEIO do preview de arrasto e uma resposta correta (pode
/// ser uma transicao de cena de verdade), diferente do frame inicial.
fn is_effectively_black(rgba: &[u8]) -> bool {
    const BRIGHTNESS_THRESHOLD: u64 = 12; // 0-255, bem escuro mesmo
    let mut sum: u64 = 0;
    let mut count: u64 = 0;
    for px in rgba.chunks_exact(4).step_by(8) {
        sum += px[0] as u64 + px[1] as u64 + px[2] as u64;
        count += 1;
    }
    count == 0 || (sum / (count * 3)) < BRIGHTNESS_THRESHOLD
}

struct ThumbnailSession {
    demuxer: Demuxer,
    path: String,
    metadata: media_logic::metadata_wire::MediaMetadata,
    cancel: CancelGuard<'static>,
}

static SESSIONS: Mutex<Option<HashMap<u64, ThumbnailSession>>> = Mutex::new(None);
static NEXT_SESSION_ID: AtomicU64 = AtomicU64::new(1);

fn take_session(id: u64) -> Option<ThumbnailSession> {
    SESSIONS.lock().ok()?.as_mut()?.remove(&id)
}

/// Opens the remote source once; metadata and frame come from the same session (release with `close_session`).
pub fn open_session(path: &str, cancel_token: u64) -> Option<u64> {
    let cancel = THUMBNAIL_CANCELS.register(cancel_token);
    if cancel.is_cancelled() {
        return None;
    }
    ffmpeg::init().ok()?;
    let demuxer = Demuxer::open_probe(path, Some(cancel.handle().clone())).ok()?;
    if cancel.is_cancelled() {
        return None;
    }
    let metadata = crate::metadata::extract_from(&demuxer, path);
    let session = ThumbnailSession {
        demuxer,
        path: path.to_string(),
        metadata,
        cancel,
    };
    let id = NEXT_SESSION_ID.fetch_add(1, Ordering::Relaxed);
    SESSIONS
        .lock()
        .ok()?
        .get_or_insert_with(HashMap::new)
        .insert(id, session);
    Some(id)
}

pub fn session_metadata_wire(id: u64) -> Option<String> {
    let guard = SESSIONS.lock().ok()?;
    Some(media_logic::metadata_wire::encode(
        &guard.as_ref()?.get(&id)?.metadata,
    ))
}

/// Releases the session; idempotent.
pub fn close_session(id: u64) {
    drop(take_session(id));
}

/// Decodes the thumbnail frame. The session goes back to the map until `close_session`, so the
/// metadata read after the decode carries the stereo layout the pixels revealed.
pub fn decode_session(id: u64, max_width: u32, max_height: u32) -> Option<ThumbnailImage> {
    let mut session = take_session(id)?;
    let image = generate_from_session(&mut session, max_width, max_height);
    if let Ok(mut sessions) = SESSIONS.lock() {
        sessions
            .get_or_insert_with(HashMap::new)
            .insert(id, session);
    }
    image
}

/// Software-decodes one frame without MediaCodec from the open session; None on failure.
fn generate_from_session(
    session: &mut ThumbnailSession,
    max_width: u32,
    max_height: u32,
) -> Option<ThumbnailImage> {
    if max_width == 0 || max_height == 0 {
        return None;
    }
    let cancel = session.cancel.handle().clone();
    if cancel.is_stopped() {
        return None;
    }

    let path = session.path.as_str();
    let demuxer = &mut session.demuxer;
    let video_stream_index = demuxer.video_stream_index?;

    let stream = demuxer.input_context.stream(video_stream_index)?;
    let mut codec_context =
        ffmpeg::codec::context::Context::from_parameters(stream.parameters()).ok()?;
    // Trabalho 3: thread_count = 1 elimina o pool de threads e DPB gigante do decoder
    // por software em resoluções 8K/4K durante geração de miniaturas.
    codec_context.set_threading(ffmpeg::threading::Config {
        kind: ffmpeg::threading::Type::None,
        count: 1,
    });
    let mut decoder = codec_context.decoder().video().ok()?;

    if cancel.is_stopped() {
        return None;
    }

    // Trabalho 4: detecção 3D gratuita antes de borrows mutáveis do demuxer
    let (mut format_3d, confidence, _) =
        crate::format3d_detect::detect(demuxer, path, decoder.width(), decoder.height());

    let primary_target_us =
        thumbnail_seek::primary_seek_target_us(demuxer.input_context.duration());

    // Above 4K a single-thread software decode of one frame takes seconds and a large DPB. While
    // no playback holds a MediaCodec, the hardware decoder is free for it; if it fails, the
    // software path below still runs.
    if decoder.width().saturating_mul(decoder.height()) > MAX_STRIP_SOURCE_PIXELS
        && !crate::playback::playback_active()
    {
        let hw_image = generate_thumbnail_hw(
            demuxer,
            video_stream_index,
            decoder.width(),
            decoder.height(),
            primary_target_us,
            format_3d,
            max_width,
            max_height,
            &cancel,
        );
        if hw_image.is_some() {
            return hw_image;
        }
        if cancel.is_stopped() {
            return None;
        }
    }

    let _ = demuxer
        .input_context
        .seek(primary_target_us, ..primary_target_us);
    let mut image = decode_and_scale(
        demuxer,
        &mut decoder,
        video_stream_index,
        max_width,
        max_height,
        &mut format_3d,
        confidence,
        &cancel,
    );

    for fallback_us in thumbnail_seek::fallback_seek_targets_us(primary_target_us) {
        if cancel.is_stopped() {
            return None;
        }
        let is_useless = image
            .as_ref()
            .map(|img| is_effectively_black(&img.rgba))
            .unwrap_or(true);
        if !is_useless {
            break;
        }
        if demuxer
            .input_context
            .seek(fallback_us, ..fallback_us)
            .is_err()
        {
            continue;
        }
        // Flush obrigatorio apos o seek (mesmo motivo documentado em
        // generate_strip): sem isto o decoder tenta usar frames de
        // referencia de antes do seek, produzindo lixo em vez de so falhar.
        decoder.flush();
        image = decode_and_scale(
            demuxer,
            &mut decoder,
            video_stream_index,
            max_width,
            max_height,
            &mut format_3d,
            confidence,
            &cancel,
        );
    }

    if image.is_some() {
        session.metadata.apply_visual_detection(format_3d);
    }
    image
}

/// Nucleo compartilhado por `generate()` (1 frame) e `generate_strip()`
/// (N frames): decodifica o proximo frame decodificavel a partir da
/// posicao ATUAL do `Demuxer` (o chamador ja fez o seek) e escala pra RGBA.
fn decode_and_scale(
    demuxer: &mut Demuxer,
    decoder: &mut ffmpeg::decoder::Video,
    video_stream_index: usize,
    max_width: u32,
    max_height: u32,
    format_3d: &mut Format3D,
    confidence: media_logic::format3d::DetectionConfidence,
    cancel: &InterruptHandle,
) -> Option<ThumbnailImage> {
    let mut decoded = ffmpeg::frame::Video::empty();
    let mut got_frame = false;
    let mut tried = 0u32;

    while tried < MAX_PACKETS_TRIED {
        if cancel.is_stopped() {
            return None;
        }
        let (stream_index, packet) = match demuxer.read_packet() {
            ReadPacketOutcome::Packet(idx, packet) => (idx, packet),
            ReadPacketOutcome::Eof | ReadPacketOutcome::Error(_) | ReadPacketOutcome::Cancelled => {
                break
            }
        };
        if stream_index != video_stream_index {
            continue;
        }
        tried += 1;
        if decoder.send_packet(&packet).is_err() {
            continue;
        }
        if decoder.receive_frame(&mut decoded).is_ok() {
            got_frame = true;
            break;
        }
    }
    if !got_frame || cancel.is_stopped() {
        return None;
    }

    let src_w = decoded.width();
    let src_h = decoded.height();
    if src_w == 0 || src_h == 0 {
        return None;
    }

    // Visual pixel detection fallback: if initial detection was Default (Flat2D) with
    // no metadata or filename hint, inspect the decoded frame using format-aware stereo detection.
    if *format_3d == Format3D::Flat2D
        && confidence == media_logic::format3d::DetectionConfidence::Default
    {
        if let Some(promoted) = crate::format3d_detect::detect_decoded_frame_stereo(
            &decoded,
            src_w as usize,
            src_h as usize,
        ) {
            *format_3d = promoted;
        }
    }

    // Trabalho 4: aplica recorte estereoscópico para formatos 3D (olho esquerdo para SBS,
    // metade superior para Over/Under) antes de escalar e antes de checar is_effectively_black.
    let crop_dims = format_3d.thumbnail_dimensions(src_w, src_h);
    let crop_w = crop_dims.width.max(2);
    let crop_h = crop_dims.height.max(2);
    decoded.set_width(crop_w);
    decoded.set_height(crop_h);

    let mut scaler = ScalingContext::get(
        decoded.format(),
        crop_w,
        crop_h,
        Pixel::RGBA,
        max_width,
        max_height,
        Flags::BILINEAR,
    )
    .ok()?;

    let mut scaled = ffmpeg::frame::Video::empty();
    scaler.run(&decoded, &mut scaled).ok()?;

    let width = max_width as usize;
    let height = max_height as usize;
    let stride = scaled.stride(0);
    let data = scaled.data(0);

    // `data(0)` vem com o linesize/stride que o FFmpeg pode alinhar/arredondar
    // pra cima — mesmo cuidado documentado em audio_decoder.rs pro buffer de
    // audio. Copia linha a linha descartando o padding do fim de cada linha,
    // em vez de usar o buffer inteiro cru.
    let mut rgba = Vec::with_capacity(width * height * 4);
    for row in 0..height {
        let start = row * stride;
        let end = start + width * 4;
        if end > data.len() {
            return None;
        }
        rgba.extend_from_slice(&data[start..end]);
    }

    Some(ThumbnailImage {
        rgba,
        width: max_width,
        height: max_height,
    })
}

/// Trilha esparsa de thumbnails (um a cada `interval_secs`) pra preview de
/// arrasto no seekbar (T-seek-ux). `rgba` concatena `count` frames de
/// `width * height * 4` bytes cada, na ordem do arquivo — a posicao do
/// frame `i` e sempre `(i + 1) * interval_secs`, entao o chamador nao
/// precisa de um array de timestamps a parte.
pub struct ThumbnailStrip {
    pub rgba: Vec<u8>,
    pub count: usize,
    pub width: u32,
    pub height: u32,
}

/// Gera `generate()` repetidas vezes reaproveitando o MESMO `Demuxer` (e
/// por tabela, a MESMA conexao de rede) entre os seeks internos, em vez de
/// reabrir a fonte a cada miniatura — mesmo raciocinio do `ConnectionCache`
/// em `demuxer.rs`, so que aqui a reuso e trivial porque tudo acontece
/// dentro de uma unica chamada sincrona (um `Demuxer::new()` so). Posicoes
/// onde o decode falha (keyframe inalcancavel, etc.) ficam com o frame
/// zerado (preto) em vez de encolher o array — mantem a aritmetica de
/// posicao `(i+1)*interval_secs` valida pro chamador mesmo com falhas
/// pontuais no meio, e casa com o contrato de silencio ja usado em
/// `generate()` (falha pontual não vira popup de erro).
const MAX_STRIP_SOURCE_PIXELS: u32 = 3840 * 2160;

pub fn generate_strip(
    path: &str,
    interval_secs: f64,
    max_width: u32,
    max_height: u32,
) -> Option<ThumbnailStrip> {
    if max_width == 0 || max_height == 0 || interval_secs <= 0.0 {
        return None;
    }
    STRIP_CANCELLED.store(false, Ordering::Relaxed);

    ffmpeg::init().ok()?;
    // Probe-sized fetches: each position reads one keyframe after a seek 15 s away, so the 4-12
    // MiB playback read-ahead was mostly bytes nobody decoded.
    let mut demuxer = Demuxer::open_probe(path, None).ok()?;
    let video_stream_index = demuxer.video_stream_index?;
    let stream = demuxer.input_context.stream(video_stream_index)?;
    let mut codec_context =
        ffmpeg::codec::context::Context::from_parameters(stream.parameters()).ok()?;
    codec_context.set_threading(ffmpeg::threading::Config {
        kind: ffmpeg::threading::Type::None,
        count: 1,
    });
    let mut decoder = codec_context.decoder().video().ok()?;

    if decoder.width().saturating_mul(decoder.height()) > MAX_STRIP_SOURCE_PIXELS {
        // Acima do limite seguro pra decode por SOFTWARE (ver comentario da
        // constante acima) — tenta decode por HARDWARE em vez de desistir.
        // MediaCodec e um ASIC dedicado, nao compete por RAM/CPU geral do
        // jeito que o software compete com a reproducao real concorrente.
        drop(decoder);
        return generate_strip_hw(
            demuxer,
            video_stream_index,
            interval_secs,
            max_width,
            max_height,
        );
    }

    let (mut format_3d, confidence, _) =
        crate::format3d_detect::detect(&demuxer, path, decoder.width(), decoder.height());

    let duration_secs = demuxer.input_context.duration() as f64 / 1_000_000.0;
    let count = (duration_secs / interval_secs).floor() as usize;
    if count == 0 {
        return None;
    }

    let frame_len = (max_width * max_height * 4) as usize;
    let mut rgba = vec![0u8; count * frame_len];
    for (i, chunk) in rgba.chunks_exact_mut(frame_len).enumerate() {
        if STRIP_CANCELLED.load(Ordering::Relaxed) {
            break;
        }
        let target_secs = (i + 1) as f64 * interval_secs;
        let target_us = (target_secs * 1_000_000.0) as i64;
        if demuxer.input_context.seek(target_us, ..target_us).is_err() {
            continue;
        }
        // Flush obrigatorio apos o seek: sem isto, o decoder tenta usar
        // frames de referencia do GOP anterior (de antes do seek) pra
        // decodificar o novo, produzindo lixo/artefatos em vez de so
        // falhar — `generate()` nunca precisou disto porque so faz UM seek
        // e decoder comeca zerado.
        decoder.flush();
        if let Some(image) = decode_and_scale(
            &mut demuxer,
            &mut decoder,
            video_stream_index,
            max_width,
            max_height,
            &mut format_3d,
            confidence,
            &InterruptHandle::new(),
        ) {
            chunk.copy_from_slice(&image.rgba);
        }
    }

    // Cancelada antes de terminar (usuario soltou o arrasto) — nao devolve um
    // resultado parcial (quase todo preto): o lado Kotlin cacheia (memoria e
    // disco) qualquer retorno nao-nulo daqui pra sempre, entao um parcial
    // cacheado ficaria preso mostrando o mesmo preview quebrado pro resto da
    // sessao. Devolver None deixa o PROXIMO arrasto tentar de novo do zero.
    if STRIP_CANCELLED.load(Ordering::Relaxed) {
        return None;
    }

    Some(ThumbnailStrip {
        rgba,
        count,
        width: max_width,
        height: max_height,
    })
}

/// Trilha por decode de HARDWARE (MediaCodec, ver `crate::decoder::HwDecoder`)
/// pra fontes acima de `MAX_STRIP_SOURCE_PIXELS` — mesma logica de
/// `generate_strip` (um seek + decode por posicao), so trocando o decoder e
/// a conversao de pixel. `configure` e chamado com `window: None`: sem
/// Surface, o MediaCodec entrega bytes YUV legiveis por CPU direto (ver
/// `RawFrame`/`decode_one_frame_raw`), evitando precisar de um contexto
/// GL/Vulkan headless soo pra ler os pixels de volta.
///
/// Recria o `HwDecoder` a cada posicao em vez de `flush()`. Medido no Quest 3: num 8K AV1, o
/// `c2.qti.av1.decoder` sem Surface entrava em erro de driver depois do primeiro flush e so 2 das 4
/// posicoes saiam (n = 11), contra 4 de 4 recriando. O `flush()` de
/// `playback/video_thread.rs` roda com Surface, outro caminho do driver. Recriar custa dezenas de
/// ms por posicao, aceitavel numa trilha gerada em background.
fn generate_strip_hw(
    mut demuxer: Demuxer,
    video_stream_index: usize,
    interval_secs: f64,
    max_width: u32,
    max_height: u32,
) -> Option<ThumbnailStrip> {
    let stream = demuxer.input_context.stream(video_stream_index)?;
    let codec_id = stream.parameters().id();
    let (mime, video_is_nal_based) = crate::decoder::mime_for_codec_id(codec_id).ok()?;

    let codec_context =
        ffmpeg::codec::context::Context::from_parameters(stream.parameters()).ok()?;
    let video_decoder_ctx = codec_context.decoder().video().ok()?;
    let src_width = video_decoder_ctx.width();
    let src_height = video_decoder_ctx.height();
    if src_width == 0 || src_height == 0 {
        return None;
    }

    let sps_pps = codec_config(&demuxer, codec_id);

    let duration_secs = demuxer.input_context.duration() as f64 / 1_000_000.0;
    let count = (duration_secs / interval_secs).floor() as usize;
    if count == 0 {
        return None;
    }

    let frame_len = (max_width * max_height * 4) as usize;
    let mut rgba = vec![0u8; count * frame_len];
    let mut ok_count = 0usize;

    let new_decoder = || {
        let mut format = MediaFormat::new();
        format.set_str("mime", mime);
        format.set_i32("width", src_width as i32);
        format.set_i32("height", src_height as i32);
        HwDecoder::new_configured_and_started(mime, &format, None)
            .inspect_err(|e| log_thumb_once(&format!("generate_strip_hw: setup falhou: {e}")))
            .ok()
    };

    for (i, chunk) in rgba.chunks_exact_mut(frame_len).enumerate() {
        if STRIP_CANCELLED.load(Ordering::Relaxed) {
            break;
        }
        let target_secs = (i + 1) as f64 * interval_secs;
        let target_us = (target_secs * 1_000_000.0) as i64;
        if demuxer.input_context.seek(target_us, ..target_us).is_err() {
            continue;
        }
        let Some(mut video_decoder) = new_decoder() else {
            continue;
        };
        if let Some(sps) = &sps_pps {
            let _ = video_decoder.decode_packet(sps, 0, 2, |_| true, || {}, || true);
        }

        match decode_and_scale_hw(
            &mut demuxer,
            &mut video_decoder,
            video_stream_index,
            video_is_nal_based,
            max_width,
            max_height,
            Format3D::Flat2D,
            || STRIP_CANCELLED.load(Ordering::Relaxed),
        ) {
            Some(image) => {
                chunk.copy_from_slice(&image.rgba);
                ok_count += 1;
            }
            None => log_thumb_once("generate_strip_hw: decode_and_scale_hw retornou None"),
        }
        let _ = video_decoder.stop();
    }

    let cancelled = STRIP_CANCELLED.load(Ordering::Relaxed);
    crate::log_info!(
        "generate_strip_hw: {ok_count}/{count} posicoes com sucesso{}",
        if cancelled {
            " (cancelada, nao sera cacheada)"
        } else {
            ""
        }
    );
    // Ver comentario equivalente em generate_strip acima: nao cachear parcial.
    if cancelled {
        return None;
    }

    Some(ThumbnailStrip {
        rgba,
        count,
        width: max_width,
        height: max_height,
    })
}

fn codec_config(demuxer: &Demuxer, codec_id: ffmpeg::codec::Id) -> Option<Vec<u8>> {
    demuxer.get_video_extradata().and_then(|ed| match codec_id {
        ffmpeg::codec::Id::HEVC => crate::hevc::extract_vps_sps_pps(&ed),
        ffmpeg::codec::Id::H264 => crate::h264::extract_sps_pps(&ed),
        ffmpeg::codec::Id::AV1 => crate::av1::extract_config_obus(&ed),
        // VP9 nao tem SPS/PPS/config OBU em banda (mesmo motivo de
        // playback.rs).
        _ => None,
    })
}

// One hardware thumbnail decode at a time: the Quest's decoder has a limited number of
// high-resolution instances, and a burst of listing thumbnails would compete for them.
static HW_THUMBNAIL_SLOT: Mutex<()> = Mutex::new(());

fn acquire_hw_thumbnail_slot(
    cancel: &InterruptHandle,
) -> Option<std::sync::MutexGuard<'static, ()>> {
    loop {
        match HW_THUMBNAIL_SLOT.try_lock() {
            Ok(guard) => return Some(guard),
            Err(std::sync::TryLockError::Poisoned(poisoned)) => return Some(poisoned.into_inner()),
            Err(std::sync::TryLockError::WouldBlock) => {
                if cancel.is_stopped() {
                    return None;
                }
                std::thread::sleep(std::time::Duration::from_millis(20));
            }
        }
    }
}

/// Listing thumbnail through MediaCodec: the same seek targets and black-frame fallbacks as the
/// software path, with a fresh decoder per seek (flush without a Surface is unreliable on the
/// Quest's decoder, see `generate_strip_hw`). The stereo
/// crop comes from the container/filename detection; the pixel-based stereo detection needs a
/// software frame and does not run here.
#[allow(clippy::too_many_arguments)]
fn generate_thumbnail_hw(
    demuxer: &mut Demuxer,
    video_stream_index: usize,
    src_width: u32,
    src_height: u32,
    primary_target_us: i64,
    format_3d: Format3D,
    max_width: u32,
    max_height: u32,
    cancel: &InterruptHandle,
) -> Option<ThumbnailImage> {
    let _slot = acquire_hw_thumbnail_slot(cancel)?;
    // Playback may have started while we waited for the hardware slot.
    if crate::playback::playback_active() {
        return None;
    }
    let codec_id = demuxer
        .input_context
        .stream(video_stream_index)?
        .parameters()
        .id();
    let (mime, video_is_nal_based) = crate::decoder::mime_for_codec_id(codec_id).ok()?;
    let config = codec_config(demuxer, codec_id);

    let new_decoder = || {
        let mut format = MediaFormat::new();
        format.set_str("mime", mime);
        format.set_i32("width", src_width as i32);
        format.set_i32("height", src_height as i32);
        HwDecoder::new_configured_and_started(mime, &format, None)
            .inspect_err(|e| log_thumb_once(&format!("generate_thumbnail_hw: setup falhou: {e}")))
            .ok()
    };

    let mut last_black: Option<ThumbnailImage> = None;
    let targets = std::iter::once(primary_target_us)
        .chain(thumbnail_seek::fallback_seek_targets_us(primary_target_us));
    for target_us in targets {
        if cancel.is_stopped() {
            return None;
        }
        if crate::playback::playback_active() {
            return last_black;
        }
        if demuxer.input_context.seek(target_us, ..target_us).is_err() {
            continue;
        }
        let mut video_decoder = new_decoder()?;
        if let Some(config) = &config {
            let _ = video_decoder.decode_packet(config, 0, 2, |_| true, || {}, || true);
        }
        let image = decode_and_scale_hw(
            demuxer,
            &mut video_decoder,
            video_stream_index,
            video_is_nal_based,
            max_width,
            max_height,
            format_3d,
            || cancel.is_stopped(),
        );
        let _ = video_decoder.stop();
        if let Some(image) = image {
            if !is_effectively_black(&image.rgba) {
                return Some(image);
            }
            last_black = Some(image);
        }
    }
    // If HW decoded every target cleanly and all came out black, accept the last decoded frame
    // instead of falling back to an expensive 8K single-threaded CPU decode of the same targets.
    // Returns `None` (software fallback) only when HW failed to produce any frame.
    last_black
}

fn log_thumb_once(msg: &str) {
    use std::sync::atomic::{AtomicBool, Ordering};
    static LOGGED: AtomicBool = AtomicBool::new(false);
    if LOGGED.swap(true, Ordering::Relaxed) {
        return;
    }
    crate::log_warn!("{}", msg);
}

/// Equivalente hardware de `decode_and_scale`: alimenta pacotes ate um
/// frame de saida ficar pronto (decoders com B-frames tem atraso de
/// reordenacao — um pacote so nao basta) ou `MAX_PACKETS_TRIED` estourar.
#[allow(clippy::too_many_arguments)]
fn decode_and_scale_hw(
    demuxer: &mut Demuxer,
    video_decoder: &mut HwDecoder,
    video_stream_index: usize,
    video_is_nal_based: bool,
    max_width: u32,
    max_height: u32,
    format_3d: Format3D,
    is_cancelled: impl Fn() -> bool,
) -> Option<ThumbnailImage> {
    let mut tried = 0u32;

    while tried < MAX_PACKETS_TRIED {
        if is_cancelled() {
            return None;
        }
        let (stream_index, packet) = match demuxer.read_packet() {
            ReadPacketOutcome::Packet(idx, packet) => (idx, packet),
            ReadPacketOutcome::Eof | ReadPacketOutcome::Error(_) | ReadPacketOutcome::Cancelled => {
                break
            }
        };
        if stream_index != video_stream_index {
            continue;
        }
        tried += 1;

        let pts = packet.pts().unwrap_or(0);
        let Some(data) = packet.data() else { continue };
        let frame_data = if video_is_nal_based {
            crate::nal::convert_avcc_to_annexb(data)
        } else {
            data.to_vec()
        };

        match video_decoder.decode_one_frame_raw(&frame_data, pts, 0) {
            Ok(Some(raw)) => return raw_frame_to_thumbnail(&raw, max_width, max_height, format_3d),
            Ok(None) => continue,
            Err(_) => break,
        }
    }
    None
}

/// Interpreta os bytes crus do MediaCodec (`RawFrame`) conforme o
/// color-format negociado em runtime e converte pra RGBA na resolucao
/// minuscula da trilha — ver `media_logic::yuv_convert` pra por que essa
/// logica vive numa crate pura e testavel em vez de aqui direto.
fn raw_frame_to_thumbnail(
    raw: &RawFrame,
    max_width: u32,
    max_height: u32,
    format_3d: Format3D,
) -> Option<ThumbnailImage> {
    use media_logic::yuv_convert::{yuv420_to_rgba_scaled, YuvLayout, YuvPlanes};

    let layout = YuvLayout::from_android_color_format(raw.color_format)?;
    let width = raw.width.max(0) as u32;
    let height = raw.height.max(0) as u32;
    if width == 0 || height == 0 {
        return None;
    }
    let stride = if raw.stride > 0 {
        raw.stride as usize
    } else {
        width as usize
    };
    let slice_height = if raw.slice_height > 0 {
        raw.slice_height as usize
    } else {
        height as usize
    };

    let y_size = stride.checked_mul(slice_height)?;
    if raw.data.len() < y_size {
        return None;
    }
    let y = &raw.data[..y_size];
    let chroma_h = slice_height / 2;

    let planes = match layout {
        YuvLayout::Planar => {
            let chroma_stride = stride / 2;
            let c_size = chroma_stride.checked_mul(chroma_h)?;
            let u_start = y_size;
            let v_start = u_start.checked_add(c_size)?;
            if raw.data.len() < v_start.checked_add(c_size)? {
                return None;
            }
            YuvPlanes {
                y,
                y_stride: stride,
                u: &raw.data[u_start..u_start + c_size],
                u_stride: chroma_stride,
                v: &raw.data[v_start..v_start + c_size],
                v_stride: chroma_stride,
            }
        }
        YuvLayout::SemiPlanar => {
            // UV intercalado (2 bytes por amostra de croma) — mesmo stride
            // em bytes do plano Y.
            let c_size = stride.checked_mul(chroma_h)?;
            let uv_start = y_size;
            if raw.data.len() < uv_start.checked_add(c_size)? {
                return None;
            }
            YuvPlanes {
                y,
                y_stride: stride,
                u: &raw.data[uv_start..uv_start + c_size],
                u_stride: stride,
                v: &[],
                v_stride: 0,
            }
        }
    };

    // One eye of a stereo frame: the crop starts at the top-left corner, so sampling only the
    // cropped width/height of the same planes is enough.
    let crop = format_3d.thumbnail_dimensions(width, height);
    let rgba = yuv420_to_rgba_scaled(
        &planes,
        layout,
        crop.width.max(2),
        crop.height.max(2),
        max_width,
        max_height,
    )?;
    Some(ThumbnailImage {
        rgba,
        width: max_width,
        height: max_height,
    })
}
