use super::{
    cheap_rand_unit, try_send_until_stopped, DemuxCommand, TaggedPacket, BUFFER_TARGETS,
    DEMUX_THREAD_TID, DEVICE_TOTAL_MEMORY_BYTES, READ_ERROR_BACKOFF_BASE, READ_ERROR_BACKOFF_CAP,
    READ_ERROR_MAX_RESUME_ATTEMPTS,
};
use crate::demuxer::Demuxer;
use crate::subtitle_loader::InlineSubtitleDecoder;
use crate::sync::SyncManager;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::thread;

/// Everything the demux thread owns or shares with the rest of the session.
pub(super) struct Context {
    pub(super) publish_thread_tids: bool,
    pub(super) start_time: f64,
    pub(super) demuxer: Demuxer,
    pub(super) command_rx: crossbeam_channel::Receiver<DemuxCommand>,
    pub(super) video_tx: crossbeam_channel::Sender<TaggedPacket>,
    pub(super) audio_tx: crossbeam_channel::Sender<TaggedPacket>,
    pub(super) generation_d: media_logic::session::Generation,
    pub(super) is_running_d: Arc<Mutex<bool>>,
    pub(super) is_playing_d: Arc<Mutex<bool>>,
    pub(super) epoch_d: Arc<AtomicU64>,
    pub(super) sync_d: Arc<SyncManager>,
    pub(super) video_idx: usize,
    pub(super) video_time_base: f64,
    pub(super) audio_time_base: f64,
    pub(super) last_enqueued_video_dts_bits_d: Arc<AtomicU64>,
    pub(super) video_bytes_queued_d: Arc<AtomicU64>,
    pub(super) audio_bytes_queued_d: Arc<AtomicU64>,
    pub(super) inline_subtitles: Vec<InlineSubtitleDecoder>,
    pub(super) subtitles_d: media_logic::subtitle_store::SubtitleStore,
    pub(super) subtitle_session_gen: u64,
}

/// Moves the packet from the timestamps of the file to those of the playback timeline.
fn shift_to_timeline(
    packet: &mut ffmpeg_next::Packet,
    time_base: f64,
    timeline: &mut media_logic::loop_timeline::LoopTimeline,
) {
    if time_base <= 0.0 {
        return;
    }
    if let Some(pts) = packet.pts() {
        timeline.observe(pts as f64 * time_base, packet.duration() as f64 * time_base);
    }
    let shift = (timeline.offset() / time_base).round() as i64;
    if shift != 0 {
        packet.set_pts(packet.pts().map(|pts| pts + shift));
        packet.set_dts(packet.dts().map(|dts| dts + shift));
    }
}

pub(super) fn run(context: Context) {
    let Context {
        publish_thread_tids,
        start_time,
        mut demuxer,
        command_rx,
        video_tx,
        audio_tx,
        generation_d,
        is_running_d,
        is_playing_d,
        epoch_d,
        sync_d,
        video_idx,
        video_time_base,
        audio_time_base,
        last_enqueued_video_dts_bits_d,
        video_bytes_queued_d,
        audio_bytes_queued_d,
        mut inline_subtitles,
        subtitles_d,
        subtitle_session_gen,
    } = context;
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
    let is_network_source = demuxer.network_stats.is_some() || demuxer.abr_buffer_level.is_some();
    let abr_buffer_level = demuxer.abr_buffer_level.clone();
    let mut timeline = media_logic::loop_timeline::LoopTimeline::new(demuxer.start_time_sec());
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
            timeline.on_seek();
            let epoch = epoch_d.fetch_add(1, Ordering::SeqCst) + 1;
            // Placeholder ate a thread de video/audio "pousar" e corrigir o
            // clock pra posicao real (ver PrerollState::take_landing) — so
            // evita a barra de progresso piscar um valor velho nesse meio-tempo.
            sync_d.update_master_clock(target_sec, epoch);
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
            crate::demuxer::ReadPacketOutcome::Packet(idx, mut packet) => {
                consecutive_read_errors = 0;
                let packet_len = packet.data().map(|d| d.len()).unwrap_or(0) as u64;
                if idx == video_idx {
                    if let Some(pts) = packet.pts() {
                        last_good_pos_sec = (pts as f64 * video_time_base).max(0.0);
                    }
                    shift_to_timeline(&mut packet, video_time_base, &mut timeline);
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
                    shift_to_timeline(&mut packet, audio_time_base, &mut timeline);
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
                // Neither the epoch nor the clock changes: the packets still queued play to the
                // end, and the next pass continues their timestamps.
                if let Some(bounds) = timeline.next_pass() {
                    sync_d.set_loop_bounds(bounds);
                }
                last_good_pos_sec = 0.0;
                consecutive_read_errors = 0;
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
                    timeline.on_seek();
                    let epoch = epoch_d.fetch_add(1, Ordering::SeqCst) + 1;
                    sync_d.update_master_clock(last_good_pos_sec, epoch);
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
                    timeline.on_seek();
                    let epoch = epoch_d.fetch_add(1, Ordering::SeqCst) + 1;
                    sync_d.update_master_clock(0.0, epoch);
                    last_good_pos_sec = 0.0;
                    consecutive_read_errors = 0;
                    last_enqueued_video_dts_bits_d.store(0.0f64.to_bits(), Ordering::Relaxed);
                    buffer_gate_state = media_logic::buffer_gate::GateState::Read;
                }
            }
        }
    }
    for sub in &inline_subtitles {
        sub.log_summary();
    }
}
