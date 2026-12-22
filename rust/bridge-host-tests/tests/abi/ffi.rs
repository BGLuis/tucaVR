//! The bridge's C ABI as its callers see it. The tests call the bridge only through these symbols,
//! so moving a function between Rust modules cannot change them. `contract.rs` checks this list
//! against the bridge sources.

use std::os::raw::{c_char, c_void};

#[repr(C)]
#[derive(Debug, Clone, Copy, Default, PartialEq)]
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
#[derive(Debug, Clone, Copy, Default, PartialEq)]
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

extern "C" {
    pub fn get_playback_is_loading() -> u32;
    pub fn get_playback_is_playing() -> u32;
    pub fn get_playback_feedback_event() -> u64;
    pub fn get_demux_thread_tid() -> i32;
    pub fn get_video_thread_tid() -> i32;
    pub fn get_audio_thread_tid() -> i32;
    pub fn set_keyboard_active(active: u32);
    pub fn get_keyboard_active() -> u32;
    pub fn set_foveation_mode(mode: u32);
    pub fn get_foveation_mode() -> u32;
    pub fn set_foveation_enabled(enabled: u32);
    pub fn get_foveation_enabled() -> u32;
    pub fn set_passthrough_enabled(enabled: u32);
    pub fn get_passthrough_enabled() -> u32;
    pub fn set_passthrough_supported(supported: u32);
    pub fn get_passthrough_supported() -> u32;
    pub fn set_passthrough_opacity(opacity: f32);
    pub fn get_passthrough_opacity() -> f32;
    pub fn set_passthrough_edge_rendering(enabled: u32);
    pub fn get_passthrough_edge_rendering() -> u32;
    pub fn set_chroma_key_enabled(mode: u32);
    pub fn get_chroma_key_enabled() -> u32;
    pub fn set_chroma_key_mode(mode: u32);
    pub fn get_chroma_key_mode() -> u32;
    pub fn set_chroma_key_color(color: u32);
    pub fn get_chroma_key_color() -> u32;
    pub fn set_chroma_key_similarity(sim: f32);
    pub fn get_chroma_key_similarity() -> f32;
    pub fn set_chroma_key_smoothness(smooth: f32);
    pub fn get_chroma_key_smoothness() -> f32;
    pub fn set_pause_on_exit(enabled: u32);
    pub fn get_pause_on_exit() -> u32;
    pub fn set_ambient_mode_enabled(enabled: u32);
    pub fn get_ambient_mode_enabled() -> u32;
    pub fn set_thermal_level(level: u32);
    pub fn get_thermal_level() -> u32;
    pub fn set_device_total_memory_bytes(bytes: u64);
    pub fn set_video_decoders(list: *const c_char);
    pub fn set_upscaling_mode(mode: u32);
    pub fn get_upscaling_mode() -> u32;
    pub fn evaluate_upscaling_ffi(
        mode: u32,
        screen_mode: u32,
        video_width: u32,
        video_height: u32,
        thermal_level: u32,
        out_render_scale: *mut f32,
        out_sharpness: *mut f32,
        out_enable_mqsr: *mut u32,
        out_enable_sgsr: *mut u32,
    );
    pub fn quality_controller_set_enabled(enabled: u32);
    pub fn quality_controller_get_enabled() -> u32;
    pub fn quality_controller_set_manual_level(level: u32);
    pub fn quality_controller_get_level() -> u32;
    pub fn quality_controller_get_reason() -> u32;
    pub fn set_supported_refresh_rates(rates: *const f32, count: u32);
    pub fn set_match_content_frame_rate(enabled: u32);
    pub fn quality_controller_evaluate_and_resolve(
        thermal_level: u32,
        smoothed_gpu_time_ms: f32,
        frame_time_ms: f32,
        dropped_fps: f32,
        current_target_fps: f32,
        upscaling_mode: u32,
        screen_mode: u32,
        video_width: u32,
        video_height: u32,
        out_render_scale: *mut f32,
        out_sharpness: *mut f32,
        out_enable_mqsr: *mut u32,
        out_enable_sgsr: *mut u32,
        out_foveation_level: *mut u32,
        out_foveation_vertical_offset: *mut f32,
        out_target_fps: *mut f32,
        out_quality_level: *mut u32,
        out_transition_reason: *mut u32,
    );
    pub fn cycle_3d_mode() -> u32;
    pub fn get_3d_mode() -> u32;
    pub fn set_3d_mode(mode: u32);
    pub fn set_screen_mode_override(mode: i32);
    pub fn reset_3d_mode();
    pub fn consume_initial_orientation(yaw: *mut f32, pitch: *mut f32, roll: *mut f32) -> u32;
    pub fn toggle_swap_eyes() -> u32;
    pub fn get_swap_eyes() -> u32;
    pub fn toggle_mono_view() -> u32;
    pub fn get_mono_view() -> u32;
    pub fn get_current_video_frame() -> *mut c_void;
    pub fn get_current_video_frame_with_crop(crop: *mut u64) -> *mut c_void;
    pub fn get_video_frames_decoded_count() -> u64;
    pub fn get_video_frames_output_count() -> u64;
    pub fn get_video_frames_dropped_count() -> u64;
    pub fn get_video_queue_depth() -> u32;
    pub fn get_video_presentation_pending() -> u32;
    pub fn get_video_sample_aspect_ratio() -> u64;
    pub fn get_video_is_hdr() -> u32;
    pub fn get_network_bytes_read() -> u64;
    pub fn get_network_last_block_fetch_ms() -> f32;
    pub fn get_network_last_block_mibs() -> f32;
    pub fn get_network_blocks_fetched() -> u64;
    pub fn get_network_blocks_discarded() -> u64;
    pub fn get_network_fetch_failures() -> u64;
    pub fn get_network_sequential_streak() -> u32;
    pub fn get_network_throttled() -> u32;
    pub fn get_audio_queue_depth() -> u32;
    pub fn get_buffered_ahead_sec() -> f32;
    pub fn get_decode_error_count() -> u64;
    pub fn get_demux_corrupt_packet_count() -> u64;
    pub fn get_audio_underrun_count() -> u64;
    pub fn get_load_phase_demux_open_ms() -> u32;
    pub fn get_load_phase_decoder_ready_ms() -> u32;
    pub fn get_load_phase_audio_ready_ms() -> u32;
    pub fn get_last_seek_latency_ms() -> u32;
    pub fn get_last_av_drift_ms() -> f32;
    pub fn toggle_play_pause();
    pub fn on_app_focus_lost();
    pub fn on_app_focus_gained();
    pub fn set_session_id(session_id: *const c_char);
    pub fn free_rust_string(ptr: *mut c_char);
    pub fn take_last_playback_error() -> *mut c_char;
    pub fn get_playback_error_count() -> i32;
    pub fn get_all_playback_errors() -> *mut c_char;
    pub fn start_smb_playback(
        host: *const c_char,
        port: i32,
        share: *const c_char,
        path: *const c_char,
        username: *const c_char,
        password: *const c_char,
        domain: *const c_char,
        start_time_sec: f32,
    );
    pub fn smb_list_shares(
        host: *const c_char,
        port: i32,
        username: *const c_char,
        password: *const c_char,
        domain: *const c_char,
    ) -> *mut c_char;
    pub fn smb_list_directory(
        host: *const c_char,
        port: i32,
        username: *const c_char,
        password: *const c_char,
        domain: *const c_char,
        share: *const c_char,
        path: *const c_char,
    ) -> *mut c_char;
    pub fn cancel_folder_scan(cancel_token: u64);
    pub fn smb_scan_folder_has_media(
        host: *const c_char,
        port: i32,
        username: *const c_char,
        password: *const c_char,
        domain: *const c_char,
        share: *const c_char,
        path: *const c_char,
        cancel_token: u64,
    ) -> *mut c_char;
    pub fn start_ftp_playback(
        host: *const c_char,
        port: i32,
        path: *const c_char,
        username: *const c_char,
        password: *const c_char,
        start_time_sec: f32,
    );
    pub fn ftp_list_directory(
        host: *const c_char,
        port: i32,
        username: *const c_char,
        password: *const c_char,
        path: *const c_char,
    ) -> *mut c_char;
    pub fn ftp_scan_folder_has_media(
        host: *const c_char,
        port: i32,
        username: *const c_char,
        password: *const c_char,
        path: *const c_char,
        cancel_token: u64,
    ) -> *mut c_char;
    pub fn start_sftp_playback(
        host: *const c_char,
        port: i32,
        path: *const c_char,
        username: *const c_char,
        password: *const c_char,
        private_key: *const c_char,
        expected_fingerprint: *const c_char,
        start_time_sec: f32,
    );
    pub fn sftp_list_directory(
        host: *const c_char,
        port: i32,
        username: *const c_char,
        password: *const c_char,
        private_key: *const c_char,
        expected_fingerprint: *const c_char,
        path: *const c_char,
    ) -> *mut c_char;
    pub fn sftp_scan_folder_has_media(
        host: *const c_char,
        port: i32,
        username: *const c_char,
        password: *const c_char,
        private_key: *const c_char,
        expected_fingerprint: *const c_char,
        path: *const c_char,
        cancel_token: u64,
    ) -> *mut c_char;
    pub fn sftp_probe_host_key(host: *const c_char, port: i32) -> *mut c_char;
    pub fn smb_close_pooled_sessions(host: *const c_char, port: i32);
    pub fn sftp_close_pooled_sessions(host: *const c_char, port: i32);
    pub fn ftp_close_pooled_sessions(host: *const c_char, port: i32);
    pub fn nfs_close_pooled_sessions(host: *const c_char, port: i32);
    pub fn start_nfs_playback(
        host: *const c_char,
        port: i32,
        export_path: *const c_char,
        file_path: *const c_char,
        version: i32,
        start_time_sec: f32,
    );
    pub fn nfs_list_directory(
        host: *const c_char,
        port: i32,
        export_path: *const c_char,
        dir_path: *const c_char,
        version: i32,
    ) -> *mut c_char;
    pub fn nfs_scan_folder_has_media(
        host: *const c_char,
        port: i32,
        export_path: *const c_char,
        dir_path: *const c_char,
        version: i32,
        cancel_token: u64,
    ) -> *mut c_char;
    pub fn nfs_list_exports(host: *const c_char, port: i32) -> *mut c_char;
    pub fn start_webdav_playback(
        host: *const c_char,
        port: i32,
        base_path: *const c_char,
        file_path: *const c_char,
        username: *const c_char,
        password: *const c_char,
        use_https: i32,
        accept_invalid_certs: i32,
        start_time_sec: f32,
    );
    pub fn webdav_list_directory(
        host: *const c_char,
        port: i32,
        base_path: *const c_char,
        dir_path: *const c_char,
        username: *const c_char,
        password: *const c_char,
        use_https: i32,
        accept_invalid_certs: i32,
    ) -> *mut c_char;
    pub fn webdav_scan_folder_has_media(
        host: *const c_char,
        port: i32,
        base_path: *const c_char,
        dir_path: *const c_char,
        username: *const c_char,
        password: *const c_char,
        use_https: i32,
        accept_invalid_certs: i32,
        cancel_token: u64,
    ) -> *mut c_char;
    /// Not called: it searches the local network of whoever runs the tests.
    #[allow(dead_code)]
    pub fn discovery_scan_network(timeout_ms: u32) -> *mut c_char;
    pub fn dlna_get_device_description(location: *const c_char) -> *mut c_char;
    pub fn dlna_browse_directory(
        control_url: *const c_char,
        object_id: *const c_char,
        start_index: u32,
        max_count: u32,
    ) -> *mut c_char;
    pub fn hls_probe_variants(url: *const c_char) -> *mut c_char;
    pub fn dash_probe_representations(url: *const c_char) -> *mut c_char;
    pub fn probe_http_url(url: *const c_char) -> *mut c_char;
    pub fn start_video_playback(path: *const c_char, start_time_sec: f32);
    pub fn stop_video_playback();
    pub fn reset_process_state();
    pub fn seek_video_playback(position: f32);
    pub fn playback_handle_allocate() -> u32;
    pub fn playback_handle_free(handle: u32) -> u32;
    pub fn playback_handle_load_failed(handle: u32) -> u32;
    pub fn get_live_playback_session_count() -> u32;
    pub fn start_video_playback_handle(handle: u32, path: *const c_char, start_time_sec: f32);
    pub fn stop_video_playback_handle(handle: u32);
    pub fn seek_video_playback_handle(handle: u32, position: f32);
    pub fn toggle_play_pause_handle(handle: u32);
    pub fn get_playback_is_playing_handle(handle: u32) -> u32;
    pub fn get_current_video_frame_handle(handle: u32) -> *mut c_void;
    pub fn get_current_video_frame_with_crop_handle(handle: u32, crop: *mut u64) -> *mut c_void;
    pub fn get_video_sample_aspect_ratio_handle(handle: u32) -> u64;
    pub fn get_video_is_hdr_handle(handle: u32) -> u32;
    pub fn get_video_progress_handle(handle: u32, current: *mut f32, total: *mut f32);
    pub fn set_video_volume(volume: f32);
    pub fn get_video_volume() -> f32;
    pub fn set_playback_speed(speed: f32);
    pub fn get_playback_speed() -> f32;
    pub fn cycle_audio_track();
    pub fn request_audio_reopen();
    pub fn get_audio_track_count() -> u32;
    pub fn get_audio_track_index() -> u32;
    pub fn set_desired_audio_track(ordinal: u32);
    pub fn set_head_pose_orientation(x: f32, y: f32, z: f32, w: f32);
    pub fn set_spatial_audio_mode(mode: u32);
    pub fn get_spatial_audio_mode() -> u32;
    pub fn set_spatial_audio_head_tracking(enabled: u32);
    pub fn get_spatial_audio_head_tracking() -> u32;
    pub fn set_audio_screen_locked(locked: u32);
    pub fn get_audio_screen_locked() -> u32;
    pub fn set_screen_orientation(x: f32, y: f32, z: f32, w: f32);
    pub fn free_rust_thumbnail_buffer(ptr: *mut u8, len: usize);
    pub fn smb_thumbnail_open(
        host: *const c_char,
        port: i32,
        username: *const c_char,
        password: *const c_char,
        domain: *const c_char,
        share: *const c_char,
        path: *const c_char,
        cancel_token: u64,
    ) -> u64;
    pub fn ftp_thumbnail_open(
        host: *const c_char,
        port: i32,
        username: *const c_char,
        password: *const c_char,
        path: *const c_char,
        cancel_token: u64,
    ) -> u64;
    pub fn sftp_thumbnail_open(
        host: *const c_char,
        port: i32,
        username: *const c_char,
        password: *const c_char,
        private_key: *const c_char,
        expected_fingerprint: *const c_char,
        path: *const c_char,
        cancel_token: u64,
    ) -> u64;
    pub fn nfs_thumbnail_open(
        host: *const c_char,
        port: i32,
        export_path: *const c_char,
        file_path: *const c_char,
        version: i32,
        cancel_token: u64,
    ) -> u64;
    pub fn webdav_thumbnail_open(
        host: *const c_char,
        port: i32,
        base_path: *const c_char,
        file_path: *const c_char,
        username: *const c_char,
        password: *const c_char,
        use_https: i32,
        accept_invalid_certs: i32,
        cancel_token: u64,
    ) -> u64;
    pub fn cancel_thumbnail_generation(cancel_token: u64);
    pub fn thumbnail_session_metadata(handle: u64) -> *mut c_char;
    pub fn thumbnail_session_decode(
        handle: u64,
        max_width: u32,
        max_height: u32,
        out_width: *mut u32,
        out_height: *mut u32,
        out_len: *mut usize,
    ) -> *mut u8;
    pub fn thumbnail_session_close(handle: u64);
    pub fn free_rust_thumbnail_strip(ptr: *mut u8, len: usize);
    pub fn smb_generate_thumbnail_strip(
        host: *const c_char,
        port: i32,
        username: *const c_char,
        password: *const c_char,
        domain: *const c_char,
        share: *const c_char,
        path: *const c_char,
        interval_secs: f32,
        max_width: u32,
        max_height: u32,
        out_width: *mut u32,
        out_height: *mut u32,
        out_count: *mut usize,
        out_len: *mut usize,
    ) -> *mut u8;
    pub fn sftp_generate_thumbnail_strip(
        host: *const c_char,
        port: i32,
        username: *const c_char,
        password: *const c_char,
        private_key: *const c_char,
        expected_fingerprint: *const c_char,
        path: *const c_char,
        interval_secs: f32,
        max_width: u32,
        max_height: u32,
        out_width: *mut u32,
        out_height: *mut u32,
        out_count: *mut usize,
        out_len: *mut usize,
    ) -> *mut u8;
    pub fn cancel_thumbnail_strip_generation();
    pub fn read_media_metadata(path: *const c_char) -> *mut c_char;
    pub fn smb_read_metadata(
        host: *const c_char,
        port: i32,
        username: *const c_char,
        password: *const c_char,
        domain: *const c_char,
        share: *const c_char,
        path: *const c_char,
    ) -> *mut c_char;
    pub fn ftp_read_metadata(
        host: *const c_char,
        port: i32,
        username: *const c_char,
        password: *const c_char,
        path: *const c_char,
    ) -> *mut c_char;
    pub fn sftp_read_metadata(
        host: *const c_char,
        port: i32,
        username: *const c_char,
        password: *const c_char,
        private_key: *const c_char,
        expected_fingerprint: *const c_char,
        path: *const c_char,
    ) -> *mut c_char;
    pub fn nfs_read_metadata(
        host: *const c_char,
        port: i32,
        export_path: *const c_char,
        file_path: *const c_char,
        version: i32,
    ) -> *mut c_char;
    pub fn webdav_read_metadata(
        host: *const c_char,
        port: i32,
        base_path: *const c_char,
        file_path: *const c_char,
        username: *const c_char,
        password: *const c_char,
        use_https: i32,
        accept_invalid_certs: i32,
    ) -> *mut c_char;
    pub fn get_video_progress(current: *mut f32, total: *mut f32);
    pub fn set_subtitle_track(track_index: i32);
    pub fn get_subtitle_track() -> i32;
    pub fn set_subtitle_offset_ms(offset_ms: i64);
    pub fn get_subtitle_offset_ms() -> i64;
    pub fn load_external_subtitle(path: *const c_char) -> u32;
    pub fn set_preferred_subtitle_language(lang: *const c_char);
    pub fn get_subtitle_track_count() -> u32;
    pub fn get_subtitle_track_info_wire() -> *mut c_char;
    pub fn get_audio_track_info_wire() -> *mut c_char;
    pub fn get_active_subtitle_text(out_buf: *mut c_char, max_len: usize) -> u32;
    pub fn has_active_pgs() -> bool;
    pub fn get_active_pgs_info(
        out_x: *mut u16,
        out_y: *mut u16,
        out_width: *mut u16,
        out_height: *mut u16,
        out_screen_w: *mut u16,
        out_screen_h: *mut u16,
    ) -> bool;
    pub fn get_active_pgs_id() -> u64;
    pub fn copy_active_pgs_rgba(out_buf: *mut u8, max_len: usize) -> u32;
    pub fn has_active_ass() -> bool;
    pub fn get_active_ass_info(
        out_info: *mut AssSubtitleInfo,
        out_text: *mut c_char,
        max_text_len: usize,
        out_spans: *mut AssSpanFfi,
        max_spans: usize,
    ) -> bool;
    pub fn download_enqueue(
        id: *const c_char,
        source_uri: *const c_char,
        destination_path: *const c_char,
    ) -> i32;
    pub fn download_pause(id: *const c_char) -> i32;
    pub fn download_resume(id: *const c_char) -> i32;
    pub fn download_cancel(id: *const c_char) -> i32;
    pub fn download_get_stats(
        id: *const c_char,
        out_downloaded: *mut u64,
        out_total: *mut u64,
        out_speed_bps: *mut u64,
        out_state: *mut u32,
    ) -> i32;
    pub fn download_set_playback_active(active: u32);
    pub fn load_video_lut_cube(data: *const u8, len: usize) -> i32;
    pub fn clear_video_lut();
    pub fn get_video_lut_generation() -> u64;
    pub fn copy_video_lut_rgba8(out_buf: *mut u8, capacity: usize, out_size: *mut u32) -> i32;
    pub fn set_network_connect_timeout_secs(secs: u32);
    pub fn get_network_connect_timeout_secs() -> u32;
}
