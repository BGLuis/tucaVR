use crate::ffi::*;
use crate::harness::*;
use core::fake;
use std::ffi::CStr;
use std::os::raw::c_char;

#[test]
fn track_choice_offset_and_language_reach_the_player() {
    let _bridge = bridge();
    unsafe {
        set_subtitle_track(1);
        assert_eq!(get_subtitle_track(), 1);
        set_subtitle_offset_ms(-120);
        assert_eq!(get_subtitle_offset_ms(), -120);
        set_preferred_subtitle_language(c("  es ").as_ptr());
        set_preferred_subtitle_language(std::ptr::null());
        assert_eq!(load_external_subtitle(c("/a.srt").as_ptr()), 2);
        assert_eq!(load_external_subtitle(c("/fail.srt").as_ptr()), 0);
        assert_eq!(load_external_subtitle(std::ptr::null()), 0);
        set_subtitle_track(-1);
    }
    assert_eq!(
        fake::calls(),
        [
            "primary.set_subtitle_track(1)",
            "primary.set_subtitle_offset_ms(-120)",
            "primary.set_preferred_subtitle_language(es)",
            "primary.set_preferred_subtitle_language()",
            "primary.load_external_subtitle(/a.srt)",
            "primary.load_external_subtitle(/fail.srt)",
            "primary.set_subtitle_track(-1)"
        ]
    );
}

#[test]
fn track_list_is_one_line_per_track() {
    let _bridge = bridge();
    unsafe {
        assert_eq!(get_subtitle_track_count(), 2);
        assert_eq!(
            take(get_subtitle_track_info_wire()).unwrap(),
            "eng\tFull text\t0\npor\tForced\t1"
        );
    }
}

#[test]
fn active_text_is_truncated_to_the_buffer() {
    let _bridge = bridge();
    let read = |len: usize| {
        let mut buf = [b'x' as c_char; 32];
        let copied = unsafe { get_active_subtitle_text(buf.as_mut_ptr(), len) };
        let text = unsafe { CStr::from_ptr(buf.as_ptr()) };
        (copied, text.to_str().unwrap().to_string())
    };
    assert_eq!(read(32), (0, String::new()));
    play("/a.mkv");
    assert_eq!(read(32), (14, "Hello subtitle".to_string()));
    assert_eq!(read(6), (5, "Hello".to_string()));
    unsafe {
        assert_eq!(get_active_subtitle_text(std::ptr::null_mut(), 8), 0);
        let mut byte = 7;
        assert_eq!(get_active_subtitle_text(&mut byte, 0), 0);
        assert_eq!(byte, 7);
    }
}

#[test]
fn pgs_image_and_geometry() {
    let _bridge = bridge();
    let mut geometry = [0u16; 6];
    let mut rgba = [0u8; 16];
    unsafe {
        let read = |g: &mut [u16; 6]| {
            let p = g.as_mut_ptr();
            get_active_pgs_info(p, p.add(1), p.add(2), p.add(3), p.add(4), p.add(5))
        };
        assert!(!has_active_pgs() && !read(&mut geometry));
        assert_eq!(get_active_pgs_id(), 0);
        assert_eq!(copy_active_pgs_rgba(rgba.as_mut_ptr(), 16), 0);
        play("/pgs.mkv");
        assert!(has_active_pgs() && read(&mut geometry));
        assert_eq!(geometry, [11, 12, 2, 1, 1920, 1080]);
        assert_eq!(get_active_pgs_id(), 1_500);
        assert_eq!(copy_active_pgs_rgba(rgba.as_mut_ptr(), 3), 3);
        assert_eq!(rgba[..4], [1, 2, 3, 0]);
        assert_eq!(copy_active_pgs_rgba(rgba.as_mut_ptr(), 16), 8);
        assert_eq!(rgba[..9], [1, 2, 3, 4, 5, 6, 7, 8, 0]);
        assert_eq!(copy_active_pgs_rgba(std::ptr::null_mut(), 16), 0);
        let null = std::ptr::null_mut();
        assert!(get_active_pgs_info(null, null, null, null, null, null));
    }
}

#[test]
fn ass_event_with_its_spans() {
    let _bridge = bridge();
    let mut info = AssSubtitleInfo::default();
    let mut text = [0 as c_char; 32];
    let mut spans = [AssSpanFfi::default(); 2];
    let span = |char_offset, char_length, bold, italic, font_size| AssSpanFfi {
        char_offset,
        char_length,
        r: 1,
        g: 2,
        b: 3,
        a: 4,
        bold,
        italic,
        _reserved: 0,
        font_size,
    };
    unsafe {
        assert!(!has_active_ass());
        assert!(!get_active_ass_info(
            &mut info,
            text.as_mut_ptr(),
            32,
            spans.as_mut_ptr(),
            2
        ));
        play("/ass.mkv");
        assert!(has_active_ass());
        assert!(get_active_ass_info(
            &mut info,
            text.as_mut_ptr(),
            32,
            spans.as_mut_ptr(),
            2
        ));
        assert_eq!(CStr::from_ptr(text.as_ptr()), c"Bold plain");
        assert_eq!(spans, [span(0, 5, 1, 0, 30.0), span(5, 5, 0, 1, 20.0)]);
        assert_eq!(
            info,
            AssSubtitleInfo {
                alignment: 8,
                has_pos: 1,
                pos_x: 12.0,
                pos_y: 34.0,
                play_res_x: 384.0,
                play_res_y: 288.0,
                start_ms: 3_000,
                end_ms: 4_000,
                span_count: 2,
            }
        );
        assert!(get_active_ass_info(
            &mut info,
            text.as_mut_ptr(),
            5,
            spans.as_mut_ptr(),
            1
        ));
        assert_eq!(CStr::from_ptr(text.as_ptr()), c"Bold");
        assert_eq!(info.span_count, 1);
        let null = std::ptr::null_mut();
        assert!(get_active_ass_info(
            null,
            std::ptr::null_mut(),
            0,
            std::ptr::null_mut(),
            0
        ));
    }
}
