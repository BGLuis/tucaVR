use crate::ffi::*;
use crate::harness::*;
use core::fake;

/// Every counter as `f64`, in one order. The fake reports a different number for each.
fn sample() -> Vec<(&'static str, f64)> {
    macro_rules! read {
        ($($name:ident),* $(,)?) => { vec![$((stringify!($name), unsafe { $name() } as f64)),*] };
    }
    read![
        get_video_frames_decoded_count,
        get_video_frames_output_count,
        get_video_frames_dropped_count,
        get_video_queue_depth,
        get_video_presentation_pending,
        get_audio_queue_depth,
        get_buffered_ahead_sec,
        get_decode_error_count,
        get_demux_corrupt_packet_count,
        get_network_bytes_read,
        get_network_last_block_fetch_ms,
        get_network_last_block_mibs,
        get_network_blocks_fetched,
        get_network_blocks_discarded,
        get_network_fetch_failures,
        get_network_sequential_streak,
        get_network_throttled,
        get_last_seek_latency_ms,
        get_load_phase_demux_open_ms,
        get_load_phase_decoder_ready_ms,
        get_load_phase_audio_ready_ms,
        get_last_av_drift_ms,
        get_audio_underrun_count,
    ]
}

const LOADED: [f64; 23] = [
    101.0, 102.0, 103.0, 104.0, 105.0, 106.0, 107.5, 108.0, 109.0, 110.0, 111.5, 112.5, 113.0,
    114.0, 115.0, 116.0, 117.0, 118.0, 119.0, 120.0, 121.0, 122.5, 123.0,
];

/// Not cached: while the controller is busy these read as 0.
const LIVE_ONLY: [&str; 6] = [
    "get_buffered_ahead_sec",
    "get_network_sequential_streak",
    "get_network_throttled",
    "get_load_phase_demux_open_ms",
    "get_load_phase_decoder_ready_ms",
    "get_load_phase_audio_ready_ms",
];

#[test]
fn each_counter_reads_its_own_value() {
    let _bridge = bridge();
    play("/a.mkv");
    for ((name, value), expected) in sample().into_iter().zip(LOADED) {
        assert_eq!(value, expected, "{name}");
    }
}

#[test]
fn counters_keep_the_last_value_while_the_player_is_busy() {
    let _bridge = bridge();
    play("/hdr.mkv");
    sample();
    unsafe {
        assert_eq!(get_video_sample_aspect_ratio(), (4 << 32) | 3);
        assert_eq!(get_video_is_hdr(), 1);
        play_blocked();
        for ((name, value), loaded) in sample().into_iter().zip(LOADED) {
            let expected = if LIVE_ONLY.contains(&name) {
                0.0
            } else {
                loaded
            };
            assert_eq!(value, expected, "{name}");
        }
        assert_eq!(get_video_sample_aspect_ratio(), (4 << 32) | 3);
        assert_eq!(get_video_is_hdr(), 1);
    }
}

#[test]
fn a_process_reset_clears_the_cached_counters() {
    let _bridge = bridge();
    play("/hdr.mkv");
    sample();
    unsafe {
        assert_eq!(get_video_is_hdr(), 1);
        reset_process_state();
        play_blocked();
        for (name, value) in sample() {
            assert_eq!(value, 0.0, "{name}");
        }
        assert_eq!(get_video_is_hdr(), 0);
    }
}

#[test]
fn the_render_loop_never_waits_for_a_busy_player() {
    let _bridge = bridge();
    unsafe {
        play("/a.mkv");
        let mut crop = 0;
        assert_eq!(get_current_video_frame() as usize, 0x1000);
        assert_eq!(
            get_current_video_frame_with_crop(&mut crop) as usize,
            0x1000
        );
        assert_eq!(crop, 0x0001_0002_0003_0004);
        assert!(!get_current_video_frame_with_crop(std::ptr::null_mut()).is_null());
        let (mut current, mut total) = (0.0, 0.0);
        get_video_progress(&mut current, &mut total);
        assert_eq!((current, total), (10.0, 100.0));
        get_video_progress(std::ptr::null_mut(), std::ptr::null_mut());

        play_blocked();
        // Any blocking lock here would hang the test: only this thread opens the gate.
        crop = 5;
        current = 6.0;
        total = 7.0;
        assert!(get_current_video_frame().is_null());
        assert!(get_current_video_frame_with_crop(&mut crop).is_null());
        get_video_progress(&mut current, &mut total);
        assert_eq!((crop, current, total), (5, 6.0, 7.0));
        assert_eq!(get_playback_is_playing(), 0);
        assert_eq!((get_audio_track_count(), get_audio_track_index()), (0, 0));
        assert_eq!(get_subtitle_track(), -1);
        assert_eq!(get_subtitle_track_count(), 0);
        set_subtitle_offset_ms(40);
        assert_eq!(get_subtitle_offset_ms(), 40);
        assert_eq!(load_external_subtitle(c("/a.srt").as_ptr()), 0);
        assert_eq!(take(get_subtitle_track_info_wire()).unwrap(), "");
        assert_eq!(take(get_audio_track_info_wire()).unwrap(), "");
        assert!(!has_active_pgs() && !has_active_ass());
        assert_eq!(get_active_pgs_id(), 0);
        let null = std::ptr::null_mut();
        assert!(!get_active_pgs_info(null, null, null, null, null, null));
        let mut rgba = [0u8; 4];
        assert_eq!(copy_active_pgs_rgba(rgba.as_mut_ptr(), 4), 0);
        let mut text = [1 as std::os::raw::c_char; 4];
        assert_eq!(get_active_subtitle_text(text.as_mut_ptr(), 4), 0);
        assert_eq!(text[0], 0);
        let (info, spans) = (std::ptr::null_mut(), std::ptr::null_mut());
        assert!(!get_active_ass_info(info, text.as_mut_ptr(), 4, spans, 0));
        fake::open_gate();
    }
    wait_idle();
}
