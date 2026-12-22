use crate::ffi::*;
use crate::harness::*;
use core::fake;

const SECOND: u32 = 1;

#[test]
fn there_is_one_secondary_handle() {
    let _bridge = bridge();
    unsafe {
        assert_eq!(playback_handle_allocate(), SECOND);
        assert_eq!(playback_handle_allocate(), u32::MAX);
        assert_eq!(playback_handle_free(0), 0);
        assert_eq!(playback_handle_free(SECOND), 1);
        wait_for_call("secondary.stop()");
        assert_eq!(playback_handle_free(SECOND), 0);
        assert_eq!(playback_handle_allocate(), SECOND);
        assert_eq!(get_live_playback_session_count(), 3);
    }
}

#[test]
fn a_handle_must_be_allocated_to_play() {
    let _bridge = bridge();
    unsafe { start_video_playback_handle(SECOND, c("/b.mkv").as_ptr(), 0.0) };
    assert!(fake::calls().is_empty());
    assert_eq!(
        fake::logs(),
        [(
            5,
            "start_video_playback_handle: handle 1 not allocated".to_string()
        )]
    );
}

#[test]
fn the_second_player_does_not_touch_the_first() {
    let _bridge = bridge();
    unsafe {
        play("/a.mkv");
        set_3d_mode(3);
        playback_handle_allocate();
        fake::clear();
        start_video_playback_handle(SECOND, std::ptr::null(), 0.0);
        start_video_playback_handle(SECOND, c("/hdr-sbs.mkv").as_ptr(), 2.5);
        wait_until("the second screen", || {
            !get_current_video_frame_handle(SECOND).is_null()
        });
        assert_eq!(
            drain_calls(),
            [
                "strip.cancel()",
                "secondary.stop()",
                "secondary.load_at(/hdr-sbs.mkv,2.5)"
            ]
        );
        assert_eq!(get_3d_mode(), 3);

        let mut crop = 0;
        assert_eq!(get_current_video_frame_handle(0) as usize, 0x1000);
        assert_eq!(get_current_video_frame_handle(SECOND) as usize, 0x2000);
        assert_eq!(
            get_current_video_frame_with_crop_handle(SECOND, &mut crop) as usize,
            0x2000
        );
        assert_eq!(crop, 0x0001_0002_0003_0004);
        assert_eq!(
            get_current_video_frame_with_crop_handle(0, &mut crop) as usize,
            0x1000
        );
        assert_eq!(get_video_sample_aspect_ratio_handle(0), (4 << 32) | 3);
        assert_eq!(
            get_video_sample_aspect_ratio_handle(SECOND),
            (16 << 32) | 11
        );
        assert_eq!(get_video_is_hdr_handle(0), 0);
        assert_eq!(get_video_is_hdr_handle(SECOND), 2);
        let (mut current, mut total) = (0.0, 0.0);
        get_video_progress_handle(0, &mut current, &mut total);
        assert_eq!((current, total), (10.0, 100.0));
        get_video_progress_handle(SECOND, &mut current, &mut total);
        assert_eq!((current, total), (20.0, 200.0));

        toggle_play_pause_handle(SECOND);
        wait_for_call("secondary.toggle_play_pause()");
        wait_until("the pause", || get_playback_is_playing_handle(SECOND) == 0);
        assert_eq!(get_playback_is_playing_handle(0), 1);
        assert_eq!(get_playback_feedback_event(), 0);
        seek_video_playback_handle(SECOND, 8.0);
        wait_for_call("secondary.seek(8)");
        seek_video_playback_handle(SECOND, -8.0);
        wait_until("the seek error", || get_playback_error_count() == 1);
        stop_video_playback_handle(SECOND);
        wait_until("the stop", || {
            get_current_video_frame_handle(SECOND).is_null()
        });
        assert_eq!(get_playback_is_playing(), 1);
    }
}

#[test]
fn handle_zero_is_the_primary_player() {
    let _bridge = bridge();
    unsafe {
        start_video_playback_handle(0, c("/a.mkv").as_ptr(), 1.0);
        wait_idle();
        toggle_play_pause_handle(0);
        assert_eq!(get_playback_is_playing(), 0);
        seek_video_playback_handle(0, 4.0);
        wait_idle();
        stop_video_playback_handle(0);
        wait_until("the stop", || get_current_video_frame().is_null());
    }
    let calls = fake::calls();
    assert_eq!(calls.iter().filter(|c| c.contains("secondary")).count(), 0);
    for call in [
        "primary.load_at(/a.mkv,1)",
        "primary.toggle_play_pause()",
        "primary.seek(4)",
    ] {
        assert!(calls.contains(&call.to_string()), "{call} in {calls:?}");
    }
}

#[test]
fn an_unknown_handle_does_nothing() {
    let _bridge = bridge();
    play("/a.mkv");
    fake::clear();
    let (mut current, mut total, mut crop) = (1.0, 2.0, 3);
    unsafe {
        start_video_playback_handle(9, c("/b.mkv").as_ptr(), 0.0);
        stop_video_playback_handle(9);
        seek_video_playback_handle(9, 1.0);
        toggle_play_pause_handle(9);
        get_video_progress_handle(9, &mut current, &mut total);
        assert!(get_current_video_frame_handle(9).is_null());
        assert!(get_current_video_frame_with_crop_handle(9, &mut crop).is_null());
        assert_eq!((current, total, crop), (1.0, 2.0, 3));
        assert_eq!(get_playback_is_playing_handle(9), 0);
        assert_eq!(get_video_sample_aspect_ratio_handle(9), (1 << 32) | 1);
        assert_eq!(get_video_is_hdr_handle(9), 0);
        assert_eq!(playback_handle_load_failed(9), 0);
    }
    assert!(fake::calls().is_empty());
}

#[test]
fn a_failed_second_screen_is_flagged_until_the_next_command() {
    let _bridge = bridge();
    unsafe {
        playback_handle_allocate();
        start_video_playback_handle(SECOND, c("/fail.mkv").as_ptr(), 0.0);
        wait_until("the failure", || playback_handle_load_failed(SECOND) == 1);
        assert_eq!(take(take_last_playback_error()).unwrap(), "\"open failed\"");
        stop_video_playback_handle(SECOND);
        assert_eq!(playback_handle_load_failed(SECOND), 0);
        play("/fail.mkv");
        assert_eq!(playback_handle_load_failed(0), 0);
    }
}

#[test]
fn a_busy_second_player_never_blocks_the_render_loop() {
    let _bridge = bridge();
    unsafe {
        playback_handle_allocate();
        start_video_playback_handle(SECOND, c("/hdr.mkv").as_ptr(), 0.0);
        wait_until("the load", || get_video_is_hdr_handle(SECOND) == 2);
        fake::close_gate();
        start_video_playback_handle(SECOND, c("/gate.mkv").as_ptr(), 0.0);
        wait_for_call("secondary.load_at(/gate.mkv,0)");
        let (mut current, mut total, mut crop) = (1.0, 2.0, 3);
        assert!(get_current_video_frame_handle(SECOND).is_null());
        assert!(get_current_video_frame_with_crop_handle(SECOND, &mut crop).is_null());
        get_video_progress_handle(SECOND, &mut current, &mut total);
        assert_eq!((current, total, crop), (1.0, 2.0, 3));
        assert_eq!(get_video_sample_aspect_ratio_handle(SECOND), (1 << 32) | 1);
        assert_eq!(get_video_is_hdr_handle(SECOND), 2, "keeps the tone mapping");
        assert_eq!(get_playback_is_playing_handle(SECOND), 0);
        on_app_focus_lost();
        fake::open_gate();
        wait_for_call("secondary.on_focus_lost()");
    }
}

#[test]
fn a_second_player_stopped_by_a_decoder_error_reloads_on_play() {
    let _bridge = bridge();
    unsafe {
        playback_handle_allocate();
        start_video_playback_handle(SECOND, c("/fatal-stuck.mkv").as_ptr(), 0.0);
        wait_for_call("secondary.load_at(/fatal-stuck.mkv,0)");
        toggle_play_pause_handle(SECOND);
        wait_until("the reload error", || get_playback_error_count() == 1);
        assert_eq!(take(take_last_playback_error()).unwrap(), "reload failed");
    }
}

#[test]
fn the_second_player_only_runs_the_newest_command() {
    let _bridge = bridge();
    unsafe {
        playback_handle_allocate();
        fake::close_gate();
        start_video_playback_handle(1, c("/gate.mkv").as_ptr(), 0.0);
        wait_for_call("secondary.load_at(/gate.mkv,0)");
        start_video_playback_handle(1, c("/queued.mkv").as_ptr(), 0.0);
        stop_video_playback_handle(1);
        start_video_playback_handle(1, c("/newer.mkv").as_ptr(), 0.0);
        fake::open_gate();
        wait_for_call("secondary.load_at(/newer.mkv,0)");
        // Gives the commands that lost the race for the lock the time to run.
        std::thread::sleep(std::time::Duration::from_millis(50));
        assert!(!get_current_video_frame_handle(1).is_null());
    }
    let calls = fake::calls();
    let stops = calls.iter().filter(|c| *c == "secondary.stop()").count();
    assert_eq!(stops, 2, "one per load; calls: {calls:?}");
    assert!(!calls.iter().any(|c| c.contains("queued")));
}
