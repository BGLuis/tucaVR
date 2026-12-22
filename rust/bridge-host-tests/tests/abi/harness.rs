use crate::ffi::*;
use core::fake;
use std::ffi::{CStr, CString};
use std::os::raw::c_char;
use std::sync::{Mutex, MutexGuard, Once};
use std::time::{Duration, Instant};

static SERIAL: Mutex<()> = Mutex::new(());
static INIT: Once = Once::new();
static PANIC_LOG: Mutex<Vec<(i32, String)>> = Mutex::new(Vec::new());

/// Exclusive use of the bridge, whose state is global, starting from a reset process.
pub struct Bridge(#[allow(dead_code)] MutexGuard<'static, ()>);

pub fn bridge() -> Bridge {
    let guard = SERIAL
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner);
    INIT.call_once(|| {
        // The first use installs the bridge's logger and panic hook. The hook is exercised once
        // and then removed: it would send the failure messages of these tests to the fake logcat.
        unsafe { get_playback_is_playing() };
        let _ = std::thread::spawn(|| panic!("background thread")).join();
        *PANIC_LOG.lock().unwrap() = fake::logs();
        drop(std::panic::take_hook());
    });
    fake::open_gate();
    wait_idle();
    settle();
    unsafe {
        set_playback_speed(1.0);
        set_preferred_subtitle_language(std::ptr::null());
        set_session_id(std::ptr::null());
        set_pause_on_exit(1);
        fake::clear();
        reset_process_state();
    }
    wait_for_call("secondary.stop()");
    fake::clear();
    Bridge(guard)
}

/// Loads a last source on each player. A stop still pending from an earlier test is older than
/// these loads, so the bridge drops it instead of running it in the middle of the next test.
fn settle() {
    fake::clear();
    play("/settle.mkv");
    unsafe {
        playback_handle_allocate();
        start_video_playback_handle(1, c("/settle.mkv").as_ptr(), 0.0);
    }
    wait_for_call("secondary.load_at(/settle.mkv,0)");
}

impl Drop for Bridge {
    fn drop(&mut self) {
        fake::open_gate();
    }
}

pub fn panic_log() -> Vec<(i32, String)> {
    PANIC_LOG.lock().unwrap().clone()
}

pub fn wait_until(what: &str, condition: impl Fn() -> bool) {
    let deadline = Instant::now() + Duration::from_secs(10);
    while !condition() {
        assert!(
            Instant::now() < deadline,
            "timed out waiting for {what}; calls: {:#?}",
            fake::calls()
        );
        std::thread::sleep(Duration::from_millis(2));
    }
}

pub fn wait_for_call(call: &str) {
    wait_until(call, || fake::calls().iter().any(|c| c == call));
}

pub fn wait_idle() {
    wait_until("loads to finish", || unsafe {
        get_playback_is_loading() == 0
    });
}

/// Calls recorded since the last drain.
pub fn drain_calls() -> Vec<String> {
    let calls = fake::calls();
    fake::clear();
    calls
}

pub fn c(text: &str) -> CString {
    CString::new(text).unwrap()
}

/// Takes ownership of a string the bridge returned; `None` for null.
pub fn take(ptr: *mut c_char) -> Option<String> {
    if ptr.is_null() {
        return None;
    }
    let text = unsafe { CStr::from_ptr(ptr) }.to_str().unwrap().to_string();
    unsafe { free_rust_string(ptr) };
    Some(text)
}

pub fn play(path: &str) {
    unsafe { start_video_playback(c(path).as_ptr(), 0.0) };
    wait_idle();
}

/// Starts a load that keeps the primary controller locked until `fake::open_gate`.
pub fn play_blocked() {
    fake::close_gate();
    unsafe { start_video_playback(c("/gate.mkv").as_ptr(), 0.0) };
    wait_for_call("primary.load_at(/gate.mkv,0)");
}

/// The refresh rate the quality controller asks for, which shows the content frame rate the
/// bridge handed it: 72 Hz for 24 fps, 90 Hz for 30 fps or unknown.
pub fn target_refresh_rate() -> f32 {
    refresh_rate(1)
}

pub fn refresh_rate(match_content: u32) -> f32 {
    let null = std::ptr::null_mut::<f32>();
    let null_u32 = std::ptr::null_mut::<u32>();
    let mut fps = 0.0;
    unsafe {
        set_match_content_frame_rate(match_content);
        set_supported_refresh_rates([72.0f32, 90.0, 120.0].as_ptr(), 3);
        quality_controller_evaluate_and_resolve(
            0, 5.0, 11.0, 0.0, 90.0, 0, 0, 1920, 1080, null, null, null_u32, null_u32, null_u32,
            null, &mut fps, null_u32, null_u32,
        );
    }
    fps
}
