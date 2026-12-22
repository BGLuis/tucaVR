use crate::{cstr_to_string, log, update_network_readers, DOWNLOAD_MANAGER};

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
