use super::{
    escalate_decoder_error, saturating_sub_u64, TaggedPacket, VideoFormatSpec,
    CATCH_UP_SKIP_THRESHOLD_SEC, VIDEO_THREAD_TID,
};
use crate::decoder::HwDecoder;
use crate::sync::SyncManager;
use crate::texture::TextureOutput;
use audio::output::AudioOutput;
use ndk::native_window::NativeWindow;
use std::sync::atomic::{AtomicU32, AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::time::Instant;

/// Everything the video thread owns or shares with the rest of the session.
pub(super) struct Context {
    pub(super) publish_thread_tids: bool,
    pub(super) video_decoder: HwDecoder,
    pub(super) mime: &'static str,
    pub(super) format_spec: VideoFormatSpec,
    pub(super) window: Option<NativeWindow>,
    pub(super) sps_pps: Option<Vec<u8>>,
    pub(super) video_is_nal_based: bool,
    pub(super) configured_speed_bits: u32,
    pub(super) decoder_fps: f32,
    pub(super) late_skip_sec: f64,
    pub(super) video_time_base: f64,
    pub(super) video_rx: crossbeam_channel::Receiver<TaggedPacket>,
    pub(super) interrupt_v: media_logic::session::InterruptHandle,
    pub(super) is_running_v: Arc<Mutex<bool>>,
    pub(super) is_playing_v: Arc<Mutex<bool>>,
    pub(super) epoch_v: Arc<AtomicU64>,
    pub(super) sync_v: Arc<SyncManager>,
    pub(super) speed_bits_v: Arc<AtomicU32>,
    pub(super) texture_output_clone: Arc<Mutex<TextureOutput>>,
    pub(super) audio_output_v: Arc<Mutex<Option<AudioOutput>>>,
    pub(super) video_bytes_queued_v: Arc<AtomicU64>,
    pub(super) video_present_pending_v: Arc<AtomicU32>,
    pub(super) av_drift_v: Arc<AtomicU32>,
    pub(super) seek_started_at_v: Arc<Mutex<Option<Instant>>>,
    pub(super) seek_latency_v: Arc<AtomicU32>,
}

pub(super) fn run(context: Context) {
    let Context {
        publish_thread_tids,
        video_decoder,
        mime,
        format_spec,
        window,
        sps_pps,
        video_is_nal_based,
        configured_speed_bits,
        decoder_fps,
        late_skip_sec,
        video_time_base,
        video_rx,
        interrupt_v,
        is_running_v,
        is_playing_v,
        epoch_v,
        sync_v,
        speed_bits_v,
        texture_output_clone,
        audio_output_v,
        video_bytes_queued_v,
        video_present_pending_v,
        av_drift_v,
        seek_started_at_v,
        seek_latency_v,
    } = context;
    if publish_thread_tids {
        VIDEO_THREAD_TID.store(unsafe { libc::gettid() }, Ordering::Relaxed);
    }
    let mut applied_speed_bits = configured_speed_bits;
    let send_codec_config = |decoder: &HwDecoder| {
        if let Some(sps) = &sps_pps {
            let _ =
                decoder.decode_packet(sps, 0, 2, |_| true, || {}, || *is_running_v.lock().unwrap());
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
        let mut pending: std::collections::VecDeque<ndk::media::media_codec::OutputBuffer<'_>> =
            std::collections::VecDeque::new();
        const PRESENT_WAIT_SLICE: std::time::Duration = std::time::Duration::from_millis(10);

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
                    let inst_drift_ms =
                        ((master_clock - pts_sec) * 1000.0).clamp(i32::MIN as f64, i32::MAX as f64);
                    let prev_drift_ms = f32::from_bits(av_drift_v.load(Ordering::Relaxed));
                    let smoothed_drift_ms =
                        media_logic::sync::av_drift_ema_ms(prev_drift_ms, inst_drift_ms);
                    av_drift_v.store(smoothed_drift_ms.to_bits(), Ordering::Relaxed);
                }
            };
        }

        let mut failure: Option<(media_logic::decoder_recovery::RecoveryAction, String)> = None;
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
                recovery.on_flush();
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
                        Ok(()) => {
                            crate::log_info!("decoder operating-rate={rate:.2} (speed {speed:.2}x)")
                        }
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
                        recovery.on_frame_output();
                        pending.push_back(buf);
                    }
                    Ok(None) => break,
                    Err(e) => {
                        failure = escalate_decoder_error(&mut recovery, e);
                        break;
                    }
                }
            }
            if failure.is_none() && recovery.is_output_stalled(Instant::now()) {
                failure = Some((
                    recovery.on_output_stall(),
                    "no frame returned for the packets it accepted".to_string(),
                ));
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
                        sync_v.update_master_clock(pts_sec, current_epoch);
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
                    let packet_len = tagged.packet.data().map(|d| d.len()).unwrap_or(0) as u64;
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
                        recovery.on_flush();
                        preroll.begin();
                        last_epoch_change_at = Some(std::time::Instant::now());
                    }
                    let packet = tagged.packet;
                    let pts = packet.pts().unwrap_or(0);
                    let pts_sec = pts as f64 * video_time_base;
                    match recovery.next_packet(packet.is_key(), pts_sec) {
                        media_logic::decoder_recovery::PacketAction::Decode => {}
                        media_logic::decoder_recovery::PacketAction::Skip => continue,
                        media_logic::decoder_recovery::PacketAction::GiveUp => {
                            failure = Some((
                                media_logic::decoder_recovery::RecoveryAction::Fatal,
                                "no keyframe to resume from".to_string(),
                            ));
                            break;
                        }
                    }

                    let was_active = preroll.is_active();
                    if was_active {
                        catchup_packets += 1;
                    }

                    let lag = sync_v.get_master_clock() - pts_sec;
                    if !was_active && lag > CATCH_UP_SKIP_THRESHOLD_SEC && packet.is_key() {
                        crate::log_info!(
                            "Video catch-up: retomando decode na keyframe (lag era {lag:.2}s)"
                        );
                    }
                    if preroll.should_skip_packet(packet.is_key(), lag, CATCH_UP_SKIP_THRESHOLD_SEC)
                    {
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
                            Ok(()) => recovery.on_packet_queued(Instant::now()),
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
                                    start.elapsed().as_millis().min(u128::from(u32::MAX)) as u32;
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
}
