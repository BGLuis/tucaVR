use crate::playback_control::{
    get_current_video_frame, get_current_video_frame_with_crop, get_video_progress,
    seek_video_playback, start_video_playback, stop_video_playback, toggle_play_pause,
};
use crate::telemetry::{get_video_is_hdr, get_video_sample_aspect_ratio};
use crate::{
    begin_player_command, clear_network_source_after_failed_load, cstr_to_string,
    get_playback_is_playing, is_latest_player_command, log, secondary_controller,
    set_last_playback_error, PLAYER_COMMAND_SEQ, PLAYER_HANDLES, SECONDARY_FAILED_SEQ,
};
use media_logic::download_pause::is_network_source;
use media_logic::player_handles::{self, MAX_PLAYERS, PRIMARY_HANDLE};
use std::os::raw::c_void;
use std::sync::atomic::{AtomicU32, Ordering};

// Last HDR transfer code sampled per secondary slot, so a contended lock keeps the tone
// mapping steady instead of falling back to SDR for a frame (as LAST_VIDEO_HDR does).
static LAST_SECONDARY_HDR: [AtomicU32; MAX_PLAYERS] = [const { AtomicU32::new(0) }; MAX_PLAYERS];

// ============================================================================
// Player handles (#48): a second, video-only player for the second screen.
// Handle 0 is routed to the handle-less functions of the other modules, so its behaviour is
// unchanged.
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
