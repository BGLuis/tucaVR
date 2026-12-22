use crate::{
    CONTROLLER, LAST_AUDIO_QUEUE_DEPTH, LAST_AUDIO_UNDERRUN_COUNT, LAST_AV_DRIFT_MS,
    LAST_DECODE_ERROR_COUNT, LAST_DEMUX_CORRUPT_PACKET_COUNT, LAST_FRAMES_DECODED,
    LAST_FRAMES_DROPPED, LAST_FRAMES_OUTPUT, LAST_NETWORK_BLOCKS_DISCARDED,
    LAST_NETWORK_BLOCKS_FETCHED, LAST_NETWORK_BYTES, LAST_NETWORK_FETCH_FAILURES,
    LAST_NETWORK_LAST_BLOCK_FETCH_MS, LAST_NETWORK_LAST_BLOCK_MIBS, LAST_SEEK_LATENCY_MS,
    LAST_VIDEO_HDR, LAST_VIDEO_PRESENTATION_PENDING, LAST_VIDEO_QUEUE_DEPTH,
};
use std::sync::atomic::AtomicU64;

// (1 << 32) | 1: square pixels until a video reports its SAR.
static LAST_VIDEO_SAR: AtomicU64 = AtomicU64::new((1 << 32) | 1);

/// Debug (docs/DEBUGGING.md): total de frames REALMENTE decodificados pela
/// thread de decode, independente de quantas vezes o C++ chama
/// get_current_video_frame() (playback_control.rs) pra observar isso. O C++ amostra este
/// contador ao longo do tempo e calcula um delta (frames/segundo real do
/// decode) pra comparar contra o vidFps que ele mesmo calcula por polling —
/// se os dois nao baterem, o gargalo esta no lado do consumo (import/cache
/// Vulkan, taxa de polling do render loop), nao no decode em si. try_lock
/// pelo mesmo motivo de get_current_video_frame() (chamada automatica
/// e periodica, nunca deve bloquear o render loop); em contencao devolve o
/// ultimo valor conhecido (ver LAST_FRAMES_DECODED em lib.rs), nao 0.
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
