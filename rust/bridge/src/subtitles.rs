use crate::{
    cstr_to_string, string_to_c_char, CONTROLLER, PREFERRED_SUBTITLE_LANGUAGE, SUBTITLE_OFFSET_MS,
};
use std::sync::atomic::Ordering;

// ============================================================================
// Legendas (SRT / WebVTT — Fase 0.2 T9.1-T9.6)
// ============================================================================

#[no_mangle]
pub extern "C" fn set_subtitle_track(track_index: i32) {
    if let Ok(mut controller) = CONTROLLER.try_lock() {
        controller.set_subtitle_track(track_index);
    } else {
        std::thread::spawn(move || {
            if let Ok(mut controller) = CONTROLLER.lock() {
                controller.set_subtitle_track(track_index);
            }
        });
    }
}

#[no_mangle]
pub extern "C" fn get_subtitle_track() -> i32 {
    if let Ok(controller) = CONTROLLER.try_lock() {
        controller.get_subtitle_track()
    } else {
        -1
    }
}

#[no_mangle]
pub extern "C" fn set_subtitle_offset_ms(offset_ms: i64) {
    SUBTITLE_OFFSET_MS.store(offset_ms, Ordering::Relaxed);
    if let Ok(mut controller) = CONTROLLER.try_lock() {
        controller.set_subtitle_offset_ms(offset_ms);
    }
}

#[no_mangle]
pub extern "C" fn get_subtitle_offset_ms() -> i64 {
    if let Ok(controller) = CONTROLLER.try_lock() {
        controller.get_subtitle_offset_ms()
    } else {
        SUBTITLE_OFFSET_MS.load(Ordering::Relaxed)
    }
}

#[no_mangle]
pub extern "C" fn load_external_subtitle(path: *const std::os::raw::c_char) -> u32 {
    let path_str = match unsafe { cstr_to_string(path) } {
        Some(s) => s,
        None => return 0,
    };
    if let Ok(mut controller) = CONTROLLER.try_lock() {
        controller.load_external_subtitle(&path_str).unwrap_or(0)
    } else {
        0
    }
}

/// Define o idioma do sistema (ex.: `"pt-BR"`) para a auto-seleção de faixa de
/// legenda embutida — T7.6. Deve ser chamado antes de `load_video_playback`
/// para ter efeito no arquivo carregado a seguir.
/// Totalmente lock-free em relação ao CONTROLLER para nunca travar a thread de UI do Android.
#[no_mangle]
pub extern "C" fn set_preferred_subtitle_language(lang: *const std::os::raw::c_char) {
    let lang_str = unsafe { cstr_to_string(lang) }.unwrap_or_default();
    let trimmed = lang_str.trim().to_string();
    if let Ok(mut pref) = PREFERRED_SUBTITLE_LANGUAGE.write() {
        *pref = if trimmed.is_empty() {
            None
        } else {
            Some(trimmed.clone())
        };
    }
    if let Ok(mut controller) = CONTROLLER.try_lock() {
        controller.set_preferred_subtitle_language(&trimmed);
    }
}

#[no_mangle]
pub extern "C" fn get_subtitle_track_count() -> u32 {
    if let Ok(controller) = CONTROLLER.try_lock() {
        controller.get_subtitle_track_count() as u32
    } else {
        0
    }
}

#[no_mangle]
pub extern "C" fn get_subtitle_track_info_wire() -> *mut std::os::raw::c_char {
    if let Ok(controller) = CONTROLLER.try_lock() {
        let count = controller.get_subtitle_track_count();
        let mut lines = Vec::with_capacity(count);
        for i in 0..count {
            if let Some(info) = controller.get_subtitle_track_info(i) {
                lines.push(format!(
                    "{}\t{}\t{}",
                    info.language.replace(['\t', '\n'], " "),
                    info.title.replace(['\t', '\n'], " "),
                    if info.is_external { 1 } else { 0 }
                ));
            }
        }
        string_to_c_char(lines.join("\n"))
    } else {
        string_to_c_char(String::new())
    }
}

#[no_mangle]
pub extern "C" fn get_audio_track_info_wire() -> *mut std::os::raw::c_char {
    if let Ok(controller) = CONTROLLER.try_lock() {
        let wire = media_logic::track_info::format_audio_track_info_wire(
            controller.get_available_audio_tracks(),
        );
        string_to_c_char(wire)
    } else {
        string_to_c_char(String::new())
    }
}

#[no_mangle]
pub extern "C" fn get_active_subtitle_text(
    out_buf: *mut std::os::raw::c_char,
    max_len: usize,
) -> u32 {
    if out_buf.is_null() || max_len == 0 {
        return 0;
    }
    if let Ok(controller) = CONTROLLER.try_lock() {
        if let Some(text) = controller.get_active_subtitle_text() {
            let bytes = text.as_bytes();
            let copy_len = bytes.len().min(max_len - 1);
            unsafe {
                std::ptr::copy_nonoverlapping(bytes.as_ptr(), out_buf as *mut u8, copy_len);
                *out_buf.add(copy_len) = 0;
            }
            return copy_len as u32;
        }
    }
    unsafe {
        *out_buf = 0;
    }
    0
}

// ============================================================================
// Legendas Avançadas ASS/SSA e PGS (Fase 0.3 Seção 7)
// ============================================================================

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct PgsSubtitleInfo {
    pub x: u16,
    pub y: u16,
    pub width: u16,
    pub height: u16,
    pub screen_width: u16,
    pub screen_height: u16,
    pub start_ms: u64,
    pub end_ms: u64,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct AssSpanFfi {
    pub char_offset: u32,
    pub char_length: u32,
    pub r: u8,
    pub g: u8,
    pub b: u8,
    pub a: u8,
    pub bold: u8,
    pub italic: u8,
    pub _reserved: u16,
    pub font_size: f32,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct AssSubtitleInfo {
    pub alignment: u32,
    pub has_pos: u32,
    pub pos_x: f32,
    pub pos_y: f32,
    pub play_res_x: f32,
    pub play_res_y: f32,
    pub start_ms: u64,
    pub end_ms: u64,
    pub span_count: u32,
}

#[no_mangle]
pub extern "C" fn has_active_pgs() -> bool {
    if let Ok(controller) = CONTROLLER.try_lock() {
        controller.with_active_pgs(|_| ()).is_some()
    } else {
        false
    }
}

#[no_mangle]
pub extern "C" fn get_active_pgs_info(
    out_x: *mut u16,
    out_y: *mut u16,
    out_width: *mut u16,
    out_height: *mut u16,
    out_screen_w: *mut u16,
    out_screen_h: *mut u16,
) -> bool {
    if let Ok(controller) = CONTROLLER.try_lock() {
        return controller
            .with_active_pgs(|pgs| unsafe {
                if !out_x.is_null() {
                    *out_x = pgs.x;
                }
                if !out_y.is_null() {
                    *out_y = pgs.y;
                }
                if !out_width.is_null() {
                    *out_width = pgs.width;
                }
                if !out_height.is_null() {
                    *out_height = pgs.height;
                }
                if !out_screen_w.is_null() {
                    *out_screen_w = pgs.screen_width;
                }
                if !out_screen_h.is_null() {
                    *out_screen_h = pgs.screen_height;
                }
            })
            .is_some();
    }
    false
}

#[no_mangle]
pub extern "C" fn get_active_pgs_id() -> u64 {
    if let Ok(controller) = CONTROLLER.try_lock() {
        if let Some(id) = controller.with_active_pgs(|pgs| pgs.start_ms) {
            return id;
        }
    }
    0
}

#[no_mangle]
pub extern "C" fn copy_active_pgs_rgba(out_buf: *mut u8, max_len: usize) -> u32 {
    if out_buf.is_null() || max_len == 0 {
        return 0;
    }
    if let Ok(controller) = CONTROLLER.try_lock() {
        if let Some(copy_len) = controller.with_active_pgs(|pgs| {
            let copy_len = pgs.rgba.len().min(max_len);
            unsafe {
                std::ptr::copy_nonoverlapping(pgs.rgba.as_ptr(), out_buf, copy_len);
            }
            copy_len as u32
        }) {
            return copy_len;
        }
    }
    0
}

#[no_mangle]
pub extern "C" fn has_active_ass() -> bool {
    if let Ok(controller) = CONTROLLER.try_lock() {
        controller.with_active_ass_event(|_, _| ()).is_some()
    } else {
        false
    }
}

#[no_mangle]
pub extern "C" fn get_active_ass_info(
    out_info: *mut AssSubtitleInfo,
    out_text: *mut std::os::raw::c_char,
    max_text_len: usize,
    out_spans: *mut AssSpanFfi,
    max_spans: usize,
) -> bool {
    if let Ok(controller) = CONTROLLER.try_lock() {
        return controller
            .with_active_ass_event(|event, script_info| {
                if !out_info.is_null() {
                    let info = AssSubtitleInfo {
                        alignment: event.alignment as u32,
                        has_pos: if event.pos.is_some() { 1 } else { 0 },
                        pos_x: event.pos.map(|p| p.0).unwrap_or(0.0),
                        pos_y: event.pos.map(|p| p.1).unwrap_or(0.0),
                        play_res_x: script_info.play_res_x as f32,
                        play_res_y: script_info.play_res_y as f32,
                        start_ms: event.start_ms,
                        end_ms: event.end_ms,
                        span_count: event.spans.len().min(max_spans) as u32,
                    };
                    unsafe {
                        *out_info = info;
                    }
                }

                if !out_text.is_null() && max_text_len > 0 {
                    let bytes = event.text.as_bytes();
                    let copy_len = bytes.len().min(max_text_len - 1);
                    unsafe {
                        std::ptr::copy_nonoverlapping(
                            bytes.as_ptr(),
                            out_text as *mut u8,
                            copy_len,
                        );
                        *out_text.add(copy_len) = 0;
                    }
                }

                if !out_spans.is_null() && max_spans > 0 {
                    let count = event.spans.len().min(max_spans);
                    let mut current_offset: u32 = 0;
                    for i in 0..count {
                        let span = &event.spans[i];
                        let span_len = span.text.len() as u32;
                        let ffi_span = AssSpanFfi {
                            char_offset: current_offset,
                            char_length: span_len,
                            r: span.colour.r,
                            g: span.colour.g,
                            b: span.colour.b,
                            a: span.colour.a,
                            bold: if span.bold { 1 } else { 0 },
                            italic: if span.italic { 1 } else { 0 },
                            _reserved: 0,
                            font_size: span.font_size,
                        };
                        unsafe {
                            *out_spans.add(i) = ffi_span;
                        }
                        current_offset += span_len;
                    }
                }
            })
            .is_some();
    }
    false
}
