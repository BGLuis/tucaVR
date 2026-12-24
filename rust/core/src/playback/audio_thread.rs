use super::{saturating_sub_u64, try_send_sample_until_stopped, TaggedPacket, AUDIO_THREAD_TID};
use crate::audio_decoder::AudioDecoder;
use crate::sync::SyncManager;
use audio::output::AudioOutput;
use std::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, Ordering};
use std::sync::{Arc, Mutex};

/// Everything the audio thread owns or shares with the rest of the session.
pub(super) struct Context {
    pub(super) publish_thread_tids: bool,
    pub(super) audio_decoder: Option<AudioDecoder>,
    pub(super) audio_sender: Option<crossbeam_channel::Sender<f32>>,
    pub(super) audio_output_for_thread: Arc<Mutex<Option<AudioOutput>>>,
    pub(super) reopen_requested_a: Arc<AtomicBool>,
    pub(super) audio_time_base: f64,
    pub(super) audio_rx: crossbeam_channel::Receiver<TaggedPacket>,
    pub(super) is_running_a: Arc<Mutex<bool>>,
    pub(super) is_playing_a: Arc<Mutex<bool>>,
    pub(super) epoch_a: Arc<AtomicU64>,
    pub(super) sync_a: Arc<SyncManager>,
    pub(super) speed_bits_a: Arc<AtomicU32>,
    pub(super) audio_bytes_queued_a: Arc<AtomicU64>,
}

pub(super) fn run(context: Context) {
    let Context {
        publish_thread_tids,
        mut audio_decoder,
        mut audio_sender,
        audio_output_for_thread,
        reopen_requested_a,
        audio_time_base,
        audio_rx,
        is_running_a,
        is_playing_a,
        epoch_a,
        sync_a,
        speed_bits_a,
        audio_bytes_queued_a,
    } = context;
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
    const MIN_SPEED_CHANGE_INTERVAL: std::time::Duration = std::time::Duration::from_millis(200);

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
                        sync_a.update_audio_pts(pts_sec, current_epoch);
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
                        let queued_samples = audio_sender.as_ref().map(|s| s.len()).unwrap_or(0);
                        let acoustic_pts = media_logic::sync::acoustic_audio_pts(
                            pts_sec,
                            queued_samples,
                            48000,
                            2,
                            applied_speed as f64,
                        );
                        sync_a.update_audio_pts(acoustic_pts, current_epoch);

                        let head_rot = media_logic::spatial_audio::get_global_head_orientation();
                        let spatial_mode = media_logic::spatial_audio::get_global_spatial_mode();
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
}
