use crate::ffi::*;
use crate::harness::*;
use core::fake;
use std::sync::atomic::Ordering;

#[test]
fn switches_keep_their_own_value() {
    let _bridge = bridge();
    let switches: [(
        &str,
        unsafe extern "C" fn(u32),
        unsafe extern "C" fn() -> u32,
    ); 8] = [
        ("keyboard", set_keyboard_active, get_keyboard_active),
        (
            "passthrough",
            set_passthrough_enabled,
            get_passthrough_enabled,
        ),
        (
            "passthrough support",
            set_passthrough_supported,
            get_passthrough_supported,
        ),
        (
            "passthrough edges",
            set_passthrough_edge_rendering,
            get_passthrough_edge_rendering,
        ),
        ("pause on exit", set_pause_on_exit, get_pause_on_exit),
        (
            "ambient mode",
            set_ambient_mode_enabled,
            get_ambient_mode_enabled,
        ),
        (
            "quality governor",
            quality_controller_set_enabled,
            quality_controller_get_enabled,
        ),
        ("foveation", set_foveation_enabled, get_foveation_enabled),
    ];
    unsafe {
        for (_, set, _) in switches {
            set(0);
        }
        for (on, set, _) in switches {
            set(7);
            for (name, _, get) in switches {
                assert_eq!(get(), (name == on) as u32, "{name} after enabling {on}");
            }
            set(0);
        }
        set_pause_on_exit(1);
        quality_controller_set_enabled(1);
    }
}

#[test]
fn foveation_toggle_means_auto() {
    let _bridge = bridge();
    unsafe {
        set_foveation_enabled(1);
        assert_eq!(get_foveation_mode(), 4);
        set_foveation_mode(2);
        assert_eq!((get_foveation_mode(), get_foveation_enabled()), (2, 1));
        set_foveation_mode(0);
        assert_eq!(get_foveation_enabled(), 0);
    }
}

#[test]
fn image_levels_are_clamped() {
    let _bridge = bridge();
    unsafe {
        set_passthrough_opacity(3.0);
        assert_eq!(get_passthrough_opacity(), 1.0);
        set_passthrough_opacity(0.25);
        assert_eq!(get_passthrough_opacity(), 0.25);

        set_chroma_key_enabled(2);
        assert_eq!((get_chroma_key_enabled(), get_chroma_key_mode()), (2, 2));
        set_chroma_key_mode(1);
        assert_eq!((get_chroma_key_enabled(), get_chroma_key_mode()), (1, 1));
        set_chroma_key_color(0xAA12_3456);
        assert_eq!(get_chroma_key_color(), 0x12_3456);
        set_chroma_key_similarity(0.0);
        set_chroma_key_smoothness(9.0);
        assert_eq!(get_chroma_key_similarity(), 0.01);
        assert_eq!(get_chroma_key_smoothness(), 0.5);
    }
}

#[test]
fn moderate_heat_throttles_the_network_prefetch() {
    let _bridge = bridge();
    unsafe {
        set_thermal_level(1);
        assert!(!protocols::prefetch::is_thermal_throttle_active());
        set_thermal_level(2);
        assert_eq!(get_thermal_level(), 2);
        assert!(protocols::prefetch::is_thermal_throttle_active());
        set_thermal_level(0);
        assert!(!protocols::prefetch::is_thermal_throttle_active());
    }
}

#[test]
fn device_facts_reach_core() {
    let _bridge = bridge();
    unsafe {
        set_device_total_memory_bytes(8 << 30);
        set_video_decoders(std::ptr::null());
        set_video_decoders(c("video/avc\tc2.qti\t1").as_ptr());
    }
    assert_eq!(
        core::playback::DEVICE_TOTAL_MEMORY_BYTES.load(Ordering::Relaxed),
        8 << 30
    );
    assert_eq!(
        fake::calls(),
        ["decoder.set_video_decoders(video/avc\tc2.qti\t1)"]
    );
}

#[test]
fn pipeline_thread_ids_are_not_swapped() {
    let _bridge = bridge();
    core::playback::DEMUX_THREAD_TID.store(11, Ordering::Relaxed);
    core::playback::VIDEO_THREAD_TID.store(12, Ordering::Relaxed);
    core::playback::AUDIO_THREAD_TID.store(13, Ordering::Relaxed);
    unsafe {
        assert_eq!(
            [
                get_demux_thread_tid(),
                get_video_thread_tid(),
                get_audio_thread_tid()
            ],
            [11, 12, 13]
        );
    }
}

#[test]
fn upscaling_parameters_come_from_media_logic() {
    let _bridge = bridge();
    unsafe {
        set_upscaling_mode(3);
        assert_eq!(get_upscaling_mode(), 3);
        for mode in 0..4 {
            let expected = media_logic::upscaling::evaluate_upscaling(
                media_logic::upscaling::UpscalingMode::from_u32(mode),
                0,
                1280,
                720,
                1,
            );
            let (mut scale, mut sharpness, mut mqsr, mut sgsr) = (-1.0, -1.0, 9, 9);
            evaluate_upscaling_ffi(
                mode,
                0,
                1280,
                720,
                1,
                &mut scale,
                &mut sharpness,
                &mut mqsr,
                &mut sgsr,
            );
            assert_eq!(
                (scale, sharpness, mqsr, sgsr),
                (
                    expected.render_scale,
                    expected.sharpness,
                    expected.enable_mqsr as u32,
                    expected.enable_shader_sgsr as u32
                )
            );
        }
        let (f, u) = (std::ptr::null_mut(), std::ptr::null_mut());
        evaluate_upscaling_ffi(1, 0, 1280, 720, 0, f, f, u, u);
    }
}

#[test]
fn quality_governor_reports_each_resolved_parameter() {
    let _bridge = bridge();
    unsafe {
        quality_controller_set_manual_level(3);
        assert_eq!(quality_controller_get_level(), 3);
        assert_eq!(quality_controller_get_reason(), 6);

        let mut expected = media_logic::quality::QualityController::new();
        expected.set_manual_level(media_logic::quality::QualityLevel::Low);
        expected.evaluate(&media_logic::quality::QualitySample {
            thermal_level: 4,
            smoothed_gpu_time_ms: 9.0,
            frame_time_ms: 12.0,
            dropped_fps: 1.0,
            target_fps: 72.0,
        });
        let expected = expected.resolve_params(
            4,
            media_logic::upscaling::UpscalingMode::Quality,
            0,
            1280,
            720,
        );

        let (mut scale, mut sharpness, mut offset, mut fps) = (-1.0, -1.0, -1.0, -1.0);
        let (mut mqsr, mut sgsr, mut foveation, mut level, mut reason) = (99, 99, 99, 99, 99);
        quality_controller_evaluate_and_resolve(
            4,
            9.0,
            12.0,
            1.0,
            72.0,
            1,
            0,
            1280,
            720,
            &mut scale,
            &mut sharpness,
            &mut mqsr,
            &mut sgsr,
            &mut foveation,
            &mut offset,
            &mut fps,
            &mut level,
            &mut reason,
        );
        assert_eq!(level, 4, "critical heat forces the emergency level");
        assert_eq!(
            (scale, sharpness, offset, fps),
            (
                expected.render_scale,
                expected.sharpness,
                expected.foveation_vertical_offset,
                expected.target_fps
            )
        );
        assert_eq!(
            (mqsr, sgsr, foveation, level, reason),
            (
                expected.enable_mqsr as u32,
                expected.enable_shader_sgsr as u32,
                expected.foveation_level,
                expected.level.as_u32(),
                expected.last_reason as u32
            )
        );
        quality_controller_set_manual_level(1);
    }
}

#[test]
fn screen_mode_cycles_and_rejects_unknown_modes() {
    let _bridge = bridge();
    unsafe {
        for expected in 1..17 {
            assert_eq!(cycle_3d_mode(), expected);
        }
        assert_eq!(cycle_3d_mode(), 0, "17 modes, then back to 2D");
        set_3d_mode(16);
        set_3d_mode(17);
        assert_eq!(get_3d_mode(), 16);
        reset_3d_mode();
        assert_eq!(get_3d_mode(), 0);
    }
}

#[test]
fn eye_options_survive_a_new_video_but_not_a_new_process() {
    let _bridge = bridge();
    unsafe {
        assert_eq!((toggle_swap_eyes(), toggle_mono_view()), (1, 1));
        play("/a.mkv");
        assert_eq!((get_swap_eyes(), get_mono_view()), (1, 1));
        assert_eq!(toggle_mono_view(), 0);
        assert_eq!((get_swap_eyes(), get_mono_view()), (1, 0));
        reset_process_state();
        assert_eq!((get_swap_eyes(), get_mono_view()), (0, 0));
    }
}
