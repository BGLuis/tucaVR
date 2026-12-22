use crate::player_handles::stop_video_playback_handle;
use crate::settings::{
    apply_screen_mode_after_load, reset_3d_mode, reset_quality_for_new_video,
    set_quality_content_fps,
};
use crate::{
    apply_playback_preferences_before_load, begin_player_command,
    clear_network_source_after_failed_load, cstr_to_string, emit_playback_feedback,
    is_latest_player_command, log, next_player_command, reset_loading_count,
    set_last_playback_error, spawn_loading, update_network_readers, ACTIVE_LUT, CONTROLLER,
    CONTROLLERS, DESIRED_AUDIO_TRACK, ERROR_RING, FEEDBACK_EVENT, FEEDBACK_PAUSE, FEEDBACK_PLAY,
    FEEDBACK_SEEK_BACKWARD, FEEDBACK_SEEK_FORWARD, INITIAL_ORIENTATION_PENDING,
    INITIAL_ORIENTATION_PITCH, INITIAL_ORIENTATION_ROLL, INITIAL_ORIENTATION_YAW, KEYBOARD_ACTIVE,
    LAST_AUDIO_QUEUE_DEPTH, LAST_AUDIO_UNDERRUN_COUNT, LAST_AV_DRIFT_MS, LAST_DECODE_ERROR_COUNT,
    LAST_DEMUX_CORRUPT_PACKET_COUNT, LAST_FRAMES_DECODED, LAST_FRAMES_DROPPED, LAST_FRAMES_OUTPUT,
    LAST_NETWORK_BLOCKS_DISCARDED, LAST_NETWORK_BLOCKS_FETCHED, LAST_NETWORK_BYTES,
    LAST_NETWORK_FETCH_FAILURES, LAST_NETWORK_LAST_BLOCK_FETCH_MS, LAST_NETWORK_LAST_BLOCK_MIBS,
    LAST_SEEK_LATENCY_MS, LAST_VIDEO_HDR, LAST_VIDEO_PRESENTATION_PENDING, LAST_VIDEO_QUEUE_DEPTH,
    LUT_GENERATION_COUNTER, MONO_VIEW, PAUSE_ON_EXIT, PLAYBACK_SPEED_BITS, PLAYER_HANDLES,
    PRIMARY_INDEX, QUALITY_CONTROLLER, SCREEN_MODE, SCREEN_MODE_OVERRIDE, SUBTITLE_OFFSET_MS,
    SWAP_EYES,
};
use core::playback::PlaybackController;
use media_logic::download_pause::is_network_source;
use media_logic::player_handles::{MAX_PLAYERS, PRIMARY_HANDLE};
use std::os::raw::c_void;
use std::sync::atomic::{AtomicU32, Ordering};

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
    // with the reset in one step for the same reason as in begin_player_command. The loading
    // count changes session here too, before the slow stop below: a start that arrives during
    // that stop is newer than the bump, so it plays and must keep its indicator.
    let mut seq = 0;
    update_network_readers(|readers| {
        readers.reset();
        seq = next_player_command(PRIMARY_INDEX);
        reset_loading_count();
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
