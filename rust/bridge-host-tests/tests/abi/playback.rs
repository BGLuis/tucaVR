use crate::ffi::*;
use crate::harness::*;
use core::fake;

fn load_sequence(path: &str) -> Vec<String> {
    [
        "strip.cancel()",
        "primary.stop()",
        "primary.set_preferred_subtitle_language(pt-BR)",
        "primary.select_audio_track(2)",
        "primary.set_speed(1.5)",
        "primary.set_subtitle_offset_ms(-250)",
        &format!("primary.load_at({path},12.5)"),
    ]
    .map(String::from)
    .to_vec()
}

#[test]
fn a_load_stops_the_old_source_and_applies_every_preference_first() {
    let _bridge = bridge();
    unsafe {
        set_preferred_subtitle_language(c(" pt-BR ").as_ptr());
        set_desired_audio_track(2);
        set_playback_speed(1.5);
        set_subtitle_offset_ms(-250);
        fake::clear();
        start_video_playback(c("/sbs.mkv").as_ptr(), 12.5);
        wait_idle();
        assert_eq!(fake::calls(), load_sequence("/sbs.mkv"));
        assert_eq!(get_playback_is_playing(), 1);
        assert_eq!(get_3d_mode(), 1, "the detected layout");
    }
    assert_eq!(
        fake::logs(),
        [
            (4, "Loading video: /sbs.mkv".to_string()),
            (4, "Video loaded successfully!".to_string())
        ]
    );
}

#[test]
fn a_layout_chosen_by_the_user_wins_over_the_detected_one() {
    let _bridge = bridge();
    unsafe {
        set_screen_mode_override(5);
        play("/sbs.mkv");
        assert_eq!(get_3d_mode(), 5);
        for automatic in [-1, 17] {
            set_screen_mode_override(automatic);
            play("/sbs.mkv");
            assert_eq!(get_3d_mode(), 1);
        }
    }
}

#[test]
fn initial_orientation_is_delivered_once_per_load() {
    let _bridge = bridge();
    let (mut yaw, mut pitch, mut roll) = (9.0, 9.0, 9.0);
    unsafe {
        assert_eq!(
            consume_initial_orientation(&mut yaw, &mut pitch, &mut roll),
            0
        );
        assert_eq!((yaw, pitch, roll), (9.0, 9.0, 9.0));
        play("/pose.mkv");
        assert_eq!(
            consume_initial_orientation(&mut yaw, &mut pitch, &mut roll),
            1
        );
        assert_eq!((yaw, pitch, roll), (0.5, 0.25, 0.125));
        assert_eq!(
            consume_initial_orientation(&mut yaw, &mut pitch, &mut roll),
            0
        );
        play("/plain.mkv");
        assert_eq!(
            consume_initial_orientation(&mut yaw, &mut pitch, &mut roll),
            1
        );
        assert_eq!((yaw, pitch, roll), (0.0, 0.0, 0.0));
        play("/pose.mkv");
        let null = std::ptr::null_mut();
        assert_eq!(consume_initial_orientation(null, null, null), 1);
    }
}

#[test]
fn a_new_video_resets_the_quality_level_and_sets_its_frame_rate() {
    let _bridge = bridge();
    unsafe {
        quality_controller_set_enabled(1);
        quality_controller_set_manual_level(3);
        play("/24fps.mkv");
        assert_eq!(quality_controller_get_level(), 1);
        assert_eq!(quality_controller_get_reason(), 0);
        assert_eq!(target_refresh_rate(), 72.0);
        assert_eq!(refresh_rate(0), 90.0, "matching the content is optional");
        play("/fail.mkv");
        assert_eq!(target_refresh_rate(), 90.0, "a failed load clears it");
        play("/24fps.mkv");
        assert_eq!(target_refresh_rate(), 72.0);
        stop_video_playback();
        assert_eq!(target_refresh_rate(), 90.0, "stopping clears it");
        play("/24fps.mkv");
        reset_process_state();
        assert_eq!(target_refresh_rate(), 90.0, "a process reset clears it");
    }
}

#[test]
fn a_failed_load_is_reported_once_and_kept_in_the_history() {
    let _bridge = bridge();
    unsafe {
        set_session_id(c("abc").as_ptr());
        assert_eq!(take(take_last_playback_error()), None);
        play("/sbs.mkv");
        assert_eq!(get_3d_mode(), 1);
        play("/fail.mkv");
        assert_eq!(get_3d_mode(), 0, "the old video's format is gone");
        let (level, text) = fake::logs().last().unwrap().clone();
        assert_eq!(level, 6);
        assert!(text.contains("open failed"), "{text}");
        assert_eq!(get_playback_error_count(), 1);
        assert_eq!(take(take_last_playback_error()).unwrap(), "\"open failed\"");
        assert_eq!(take(take_last_playback_error()), None);
        core::log::report_playback_error("from a thread".to_string());
        assert_eq!(get_playback_error_count(), 2);
        let history = take(get_all_playback_errors()).unwrap();
        let rows: Vec<Vec<&str>> = history.lines().map(|l| l.split('\t').collect()).collect();
        assert_eq!(rows[0][1..], ["abc", "\"open failed\""]);
        assert_eq!(rows[1][1..], ["abc", "from a thread"]);
        reset_process_state();
        assert_eq!(get_playback_error_count(), 0);
        assert_eq!(take(get_all_playback_errors()).unwrap(), "");
        free_rust_string(std::ptr::null_mut());
    }
}

#[test]
fn panics_in_background_threads_reach_the_log() {
    let _bridge = bridge();
    assert!(panic_log().iter().any(|(level, text)| *level == 6
        && text.contains("PANIC: ")
        && text.contains("background")));
}

#[test]
fn an_invalid_path_loads_nothing() {
    let _bridge = bridge();
    unsafe {
        start_video_playback(std::ptr::null(), 0.0);
        start_video_playback(c"\xff".as_ptr(), 0.0);
    }
    wait_idle();
    assert_eq!(fake::calls(), ["strip.cancel()", "strip.cancel()"]);
}

#[test]
fn a_stop_overtakes_the_load_queued_before_it() {
    let _bridge = bridge();
    play_blocked();
    unsafe {
        assert_eq!(get_playback_is_loading(), 1);
        start_video_playback(c("/queued.mkv").as_ptr(), 0.0);
        stop_video_playback();
        fake::open_gate();
        wait_idle();
        wait_until("the stop", || get_current_video_frame().is_null());
    }
    assert!(!fake::calls().iter().any(|c| c.contains("queued")));
}

#[test]
fn a_stop_never_tears_down_the_source_started_after_it() {
    let _bridge = bridge();
    play_blocked();
    unsafe {
        stop_video_playback();
        start_video_playback(c("/newer.mkv").as_ptr(), 0.0);
    }
    fake::open_gate();
    wait_idle();
    // Gives a stop that lost the race for the lock the time to run.
    std::thread::sleep(std::time::Duration::from_millis(50));
    let stops = fake::calls()
        .iter()
        .filter(|c| *c == "primary.stop()")
        .count();
    assert_eq!(stops, 2, "one per load; calls: {:?}", fake::calls());
    assert!(!unsafe { get_current_video_frame() }.is_null());
}

#[test]
fn seeking_shows_its_direction_and_reports_errors() {
    let _bridge = bridge();
    play("/a.mkv");
    unsafe {
        assert_eq!(get_playback_feedback_event(), 0);
        seek_video_playback(30.0);
        wait_idle();
        assert_eq!(get_playback_feedback_event(), (1 << 32) | 3);
        seek_video_playback(5.0);
        wait_idle();
        assert_eq!(get_playback_feedback_event(), (2 << 32) | 4);
        assert_eq!(take(take_last_playback_error()), None);
        seek_video_playback(-1.0);
        wait_idle();
        assert_eq!(take(take_last_playback_error()).unwrap(), "seek failed");
    }
    assert_eq!(
        fake::logs().last().unwrap(),
        &(6, "Error seeking video: seek failed".to_string())
    );
}

#[test]
fn play_pause_toggles_and_shows_the_resulting_state() {
    let _bridge = bridge();
    play("/a.mkv");
    unsafe {
        toggle_play_pause();
        assert_eq!(get_playback_is_playing(), 0);
        assert_eq!(get_playback_feedback_event() & 0xFFFF_FFFF, 2);
        toggle_play_pause();
        assert_eq!(get_playback_is_playing(), 1);
        assert_eq!(get_playback_feedback_event() & 0xFFFF_FFFF, 1);
    }
}

#[test]
fn play_reloads_a_session_stopped_by_a_fatal_decoder_error() {
    let _bridge = bridge();
    play("/fatal.mkv");
    unsafe {
        toggle_play_pause();
        wait_idle();
        assert_eq!(get_playback_is_playing(), 1);
        assert_eq!(get_playback_feedback_event() & 0xFFFF_FFFF, 1);
        play("/fatal-stuck.mkv");
        toggle_play_pause();
        wait_idle();
        assert_eq!(take(take_last_playback_error()).unwrap(), "reload failed");
    }
    let calls = fake::calls();
    assert!(calls.contains(&"primary.reload_stopped()".to_string()));
    assert!(!calls.contains(&"primary.toggle_play_pause()".to_string()));
}

#[test]
fn play_during_a_load_that_ends_in_a_fatal_error_reloads_it() {
    let _bridge = bridge();
    fake::close_gate();
    unsafe {
        start_video_playback(c("/gate-fatal.mkv").as_ptr(), 0.0);
        wait_for_call("primary.load_at(/gate-fatal.mkv,0)");
        toggle_play_pause();
        fake::open_gate();
        wait_for_call("primary.reload_stopped()");
        wait_idle();
        assert_eq!(get_playback_is_playing(), 1);
    }
    assert!(!fake::calls().contains(&"primary.toggle_play_pause()".to_string()));
}

#[test]
fn focus_changes_reach_both_players_unless_pausing_is_off() {
    let _bridge = bridge();
    unsafe {
        on_app_focus_lost();
        on_app_focus_gained();
        assert_eq!(
            drain_calls(),
            [
                "primary.on_focus_lost()",
                "secondary.on_focus_lost()",
                "primary.on_focus_gained()",
                "secondary.on_focus_gained()"
            ]
        );
        set_pause_on_exit(0);
        on_app_focus_lost();
        assert!(fake::calls().is_empty());
    }
}

#[test]
fn commands_given_during_a_load_run_after_it() {
    let _bridge = bridge();
    play_blocked();
    unsafe {
        toggle_play_pause();
        on_app_focus_lost();
        on_app_focus_gained();
        request_audio_reopen();
        set_subtitle_track(1);
        cycle_audio_track();
        seek_video_playback(30.0);
        assert_eq!(get_playback_feedback_event(), 0, "unknown seek direction");
        set_desired_audio_track(2);
        set_preferred_subtitle_language(c("es").as_ptr());
        assert!(!fake::calls()
            .iter()
            .any(|c| c == "primary.toggle_play_pause()"));
    }
    fake::open_gate();
    for call in [
        "primary.toggle_play_pause()",
        "primary.on_focus_lost()",
        "primary.on_focus_gained()",
        "primary.request_audio_reopen()",
        "primary.set_subtitle_track(1)",
        "primary.cycle_audio_track()",
        "primary.seek(30)",
    ] {
        wait_for_call(call);
    }
    wait_idle();
    fake::clear();
    play("/next.mkv");
    let calls = fake::calls();
    assert!(calls.contains(&"primary.select_audio_track(2)".to_string()));
    assert!(calls.contains(&"primary.set_preferred_subtitle_language(es)".to_string()));
}

#[test]
fn volume_and_speed_are_clamped_and_readable_during_a_load() {
    let _bridge = bridge();
    unsafe {
        set_video_volume(2.0);
        assert_eq!(get_video_volume(), 1.0);
        set_video_volume(0.5);
        set_playback_speed(9.0);
        assert_eq!(get_playback_speed(), 4.0);
        set_playback_speed(0.1);
        assert_eq!(
            drain_calls(),
            [
                "primary.set_volume(2)",
                "primary.set_volume(0.5)",
                "primary.set_speed(4)",
                "primary.set_speed(0.25)"
            ]
        );
        play_blocked();
        set_playback_speed(2.0);
        set_video_volume(0.75);
        assert_eq!((get_playback_speed(), get_video_volume()), (2.0, 0.75));
        set_video_volume(1.0);
    }
}

#[test]
fn audio_track_commands_reach_the_player() {
    let _bridge = bridge();
    unsafe {
        set_desired_audio_track(4);
        assert_eq!((get_audio_track_count(), get_audio_track_index()), (1, 4));
        cycle_audio_track();
        wait_idle();
        request_audio_reopen();
        assert_eq!(
            fake::calls(),
            [
                "primary.select_audio_track(4)",
                "primary.cycle_audio_track()",
                "primary.request_audio_reopen()"
            ]
        );
        assert_eq!(
            take(get_audio_track_info_wire()).unwrap(),
            "0\taac\tpor\tMain mix\t2\t48000"
        );
    }
}

#[test]
fn spatial_audio_settings_are_independent() {
    let _bridge = bridge();
    unsafe {
        for mode in [1, 2, 0] {
            set_spatial_audio_mode(mode);
            assert_eq!(get_spatial_audio_mode(), mode);
        }
        set_spatial_audio_head_tracking(1);
        set_audio_screen_locked(0);
        assert_eq!(
            (get_spatial_audio_head_tracking(), get_audio_screen_locked()),
            (1, 0)
        );
        set_spatial_audio_head_tracking(0);
        set_audio_screen_locked(1);
        assert_eq!(
            (get_spatial_audio_head_tracking(), get_audio_screen_locked()),
            (0, 1)
        );
        set_audio_screen_locked(0);
        set_head_pose_orientation(0.1, 0.2, 0.3, 0.9);
        set_screen_orientation(0.4, 0.5, 0.6, 0.7);
    }
    let head = media_logic::spatial_audio::get_global_head_orientation();
    let screen = media_logic::spatial_audio::get_global_screen_orientation();
    assert_eq!((head.x, head.y, head.z, head.w), (0.1, 0.2, 0.3, 0.9));
    assert_eq!(
        (screen.x, screen.y, screen.z, screen.w),
        (0.4, 0.5, 0.6, 0.7)
    );
}

#[test]
fn a_process_reset_clears_what_a_new_session_would_inherit() {
    let _bridge = bridge();
    unsafe {
        play("/sbs-pose.mkv");
        toggle_play_pause();
        toggle_swap_eyes();
        toggle_mono_view();
        set_keyboard_active(1);
        set_screen_mode_override(5);
        set_desired_audio_track(3);
        set_subtitle_offset_ms(700);
        set_playback_speed(2.0);
        assert_eq!(playback_handle_allocate(), 1);
        fake::clear();

        reset_process_state();

        wait_for_call("secondary.stop()");
        assert_eq!(fake::calls()[0], "primary.stop()");
        assert_eq!(get_playback_feedback_event(), 0);
        assert_eq!(get_3d_mode(), 0);
        assert_eq!(get_keyboard_active(), 0);
        assert_eq!((get_swap_eyes(), get_mono_view()), (0, 0));
        let null = std::ptr::null_mut();
        assert_eq!(consume_initial_orientation(null, null, null), 0);
        assert_eq!(playback_handle_allocate(), 1, "its handle is free again");
        fake::clear();
        play("/sbs.mkv");
        assert_eq!(get_3d_mode(), 1, "the layout override is gone");
    }
    let calls = fake::calls();
    for call in [
        "primary.select_audio_track(0)",
        "primary.set_subtitle_offset_ms(0)",
        "primary.set_speed(1)",
    ] {
        assert!(calls.contains(&call.to_string()), "{call} in {calls:?}");
    }
}

#[test]
fn a_process_reset_during_a_load_stops_the_primary_and_clears_the_loading_indicator() {
    let _bridge = bridge();
    play_blocked();
    unsafe {
        assert_eq!(get_playback_is_loading(), 1);
        fake::clear();
        reset_process_state();
        assert_eq!(get_playback_is_loading(), 0);
        assert!(!fake::calls().contains(&"primary.stop()".to_string()));
        fake::open_gate();
        wait_for_call("primary.stop()");
        // Gives the old load the time to finish.
        std::thread::sleep(std::time::Duration::from_millis(50));
        assert_eq!(get_playback_is_loading(), 0);
        assert!(get_current_video_frame().is_null());
    }
}

#[test]
fn a_load_from_before_a_process_reset_does_not_touch_the_next_session() {
    let _bridge = bridge();
    play_blocked();
    unsafe {
        reset_process_state();
        start_video_playback(c("/gate-next.mkv").as_ptr(), 0.0);
        fake::pass_gate();
        wait_for_call("primary.load_at(/gate-next.mkv,0)");
        // Gives the old load and the stop of the reset the time to finish.
        std::thread::sleep(std::time::Duration::from_millis(50));
        assert_eq!(get_playback_is_loading(), 1, "the next load still runs");
        fake::open_gate();
        wait_idle();
        std::thread::sleep(std::time::Duration::from_millis(50));
        assert!(!get_current_video_frame().is_null());
    }
    let calls = fake::calls();
    let stops = calls.iter().filter(|c| *c == "primary.stop()").count();
    assert_eq!(stops, 2, "one per load; calls: {calls:?}");
}

#[test]
fn a_load_started_while_a_process_reset_stops_the_player_shows_its_indicator() {
    let _bridge = bridge();
    play("/held.mkv");
    fake::clear();
    fake::close_gate();
    let reset = std::thread::spawn(|| unsafe { reset_process_state() });
    wait_for_call("primary.stop()");
    unsafe { start_video_playback(c("/gate-next.mkv").as_ptr(), 0.0) };
    fake::pass_gate();
    reset.join().unwrap();
    wait_for_call("primary.load_at(/gate-next.mkv,0)");
    assert_eq!(unsafe { get_playback_is_loading() }, 1);
    fake::open_gate();
    wait_idle();
    assert!(!unsafe { get_current_video_frame() }.is_null());
}

#[test]
fn a_process_reset_during_a_load_stops_the_second_player_afterwards() {
    let _bridge = bridge();
    fake::close_gate();
    unsafe {
        assert_eq!(playback_handle_allocate(), 1);
        start_video_playback_handle(1, c("/gate.mkv").as_ptr(), 0.0);
        wait_for_call("secondary.load_at(/gate.mkv,0)");
        fake::clear();
        reset_process_state();
        assert!(!fake::calls().contains(&"secondary.stop()".to_string()));
        fake::open_gate();
        wait_for_call("secondary.stop()");
        wait_until("the stop", || get_current_video_frame_handle(1).is_null());
    }
}
