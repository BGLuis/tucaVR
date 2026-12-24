use crate::ffi::*;
use crate::harness::*;
use crate::http_server::{serve, Response};
use crate::network::PROTOCOLS;
use core::fake;
use std::path::PathBuf;

const COMPLETED: u32 = 3;
const FAILED: u32 = 4;
const CANCELLED: u32 = 5;
const SIZE: usize = 100_000;

struct Download {
    id: &'static str,
    destination: PathBuf,
}

impl Download {
    fn start(id: &'static str, uri: &str) -> Self {
        let destination =
            std::env::temp_dir().join(format!("tucavr-abi-{}-{id}", std::process::id()));
        let path = destination.to_str().unwrap().to_string();
        assert_eq!(
            unsafe { download_enqueue(c(id).as_ptr(), c(uri).as_ptr(), c(&path).as_ptr()) },
            0
        );
        Self { id, destination }
    }

    /// `(downloaded, total, state)`
    fn stats(&self) -> (u64, u64, u32) {
        let (mut downloaded, mut total, mut speed, mut state) = (0, 0, 0, 0);
        assert_eq!(
            unsafe {
                download_get_stats(
                    c(self.id).as_ptr(),
                    &mut downloaded,
                    &mut total,
                    &mut speed,
                    &mut state,
                )
            },
            0
        );
        (downloaded, total, state)
    }

    fn speed(&self) -> u64 {
        let (mut speed, null) = (0, std::ptr::null_mut());
        let state = std::ptr::null_mut();
        unsafe { download_get_stats(c(self.id).as_ptr(), null, null, &mut speed, state) };
        speed
    }
}

impl Drop for Download {
    fn drop(&mut self) {
        let _ = std::fs::remove_file(&self.destination);
        let _ = std::fs::remove_file(format!("{}.part", self.destination.display()));
    }
}

fn file_server() -> String {
    let port = serve(|_, _| Response {
        status: "200 OK",
        headers: "Accept-Ranges: bytes\r\n".to_string(),
        body: vec![0x42; SIZE],
    });
    format!("http://127.0.0.1:{port}/file.mkv")
}

/// Waits for the worker to reach the transfer, then checks that it is held there.
fn assert_held(download: &Download, why: &str) {
    wait_until("the download to open its source", || {
        download.stats().1 == SIZE as u64
    });
    std::thread::sleep(std::time::Duration::from_millis(400));
    assert_eq!(download.stats(), (0, SIZE as u64, 1), "{why}");
}

#[test]
fn downloads_wait_while_any_player_streams_from_the_network() {
    let _bridge = bridge();
    let uri = file_server();
    unsafe {
        play("http://example.invalid/movie.mkv");
        let download = Download::start("held", &uri);
        assert_held(&download, "the primary player streams");

        assert_eq!(playback_handle_allocate(), 1);
        start_video_playback_handle(1, c("https://example.invalid/b.mkv").as_ptr(), 0.0);
        play("/local.mkv");
        assert_held(&download, "the second player still streams");

        download_set_playback_active(1);
        stop_video_playback_handle(1);
        assert_held(&download, "the external switch is on");

        download_set_playback_active(0);
        wait_until("the download", || download.stats().2 == COMPLETED);
        assert_eq!(download.stats().0, SIZE as u64);
        assert_eq!(
            std::fs::read(&download.destination).unwrap(),
            vec![0x42; SIZE]
        );
    }
}

#[test]
fn a_failed_network_load_or_a_process_reset_releases_downloads() {
    let _bridge = bridge();
    let uri = file_server();
    play("http://example.invalid/fail.mkv");
    let after_failure = Download::start("after-failure", &uri);
    wait_until("the download", || after_failure.stats().2 == COMPLETED);

    play("http://example.invalid/movie.mkv");
    let after_reset = Download::start("after-reset", &uri);
    assert_held(&after_reset, "the primary player streams");
    unsafe { reset_process_state() };
    wait_until("the download", || after_reset.stats().2 == COMPLETED);
}

#[test]
fn every_network_protocol_holds_downloads_until_its_load_fails() {
    let _bridge = bridge();
    let uri = file_server();
    let host = c("nas");
    for (name, start, _) in PROTOCOLS {
        start(host.as_ptr(), "movie.mkv");
        wait_idle();
        let download = Download::start(name, &uri);
        assert_held(&download, name);
        start(host.as_ptr(), "fail.mkv");
        wait_until(name, || download.stats().2 == COMPLETED);
    }
}

#[test]
fn a_failed_network_load_on_the_second_player_releases_downloads() {
    let _bridge = bridge();
    unsafe {
        playback_handle_allocate();
        start_video_playback_handle(1, c("http://example.invalid/fail.mkv").as_ptr(), 0.0);
        wait_until("the failure", || playback_handle_load_failed(1) == 1);
    }
    let download = Download::start("second-failed", &file_server());
    wait_until("the download", || download.stats().2 == COMPLETED);
}

#[test]
fn an_older_failed_load_does_not_release_downloads_held_by_a_newer_one() {
    let _bridge = bridge();
    fake::close_gate();
    unsafe {
        start_video_playback(c("http://example.invalid/gate-fail.mkv").as_ptr(), 0.0);
        wait_for_call("primary.load_at(http://example.invalid/gate-fail.mkv,0)");
        start_video_playback(c("http://example.invalid/newer.mkv").as_ptr(), 0.0);
    }
    fake::open_gate();
    wait_idle();
    let download = Download::start("newer-load", &file_server());
    assert_held(&download, "the newer load streams");
}

#[test]
fn a_download_reports_its_speed() {
    let _bridge = bridge();
    // The speed is measured every 500 ms, so each request takes longer than that.
    let port = serve(|_, _| {
        std::thread::sleep(std::time::Duration::from_millis(600));
        Response {
            status: "200 OK",
            headers: "Accept-Ranges: bytes\r\n".to_string(),
            body: vec![0x42; 16 << 20],
        }
    });
    let download = Download::start("speed", &format!("http://127.0.0.1:{port}/slow.mkv"));
    wait_until("the speed", || download.speed() > 0);
    unsafe { download_cancel(c("speed").as_ptr()) };
    wait_until("the end", || download.stats().2 == CANCELLED);
}

#[test]
fn download_commands_return_their_status() {
    let _bridge = bridge();
    let null = std::ptr::null();
    unsafe {
        let id = c("bad-scheme");
        assert_eq!(download_enqueue(null, id.as_ptr(), id.as_ptr()), -1);
        assert_eq!(download_enqueue(id.as_ptr(), null, id.as_ptr()), -1);
        assert_eq!(download_enqueue(id.as_ptr(), id.as_ptr(), null), -1);

        let download = Download::start("bad-scheme", "gopher://nowhere/file");
        wait_until("the failure", || download.stats().2 == FAILED);
        assert_eq!(download_pause(id.as_ptr()), 0);
        assert_eq!(download_resume(id.as_ptr()), 0);
        wait_until("the second failure", || download.stats().2 == FAILED);
        assert_eq!(download_cancel(id.as_ptr()), 0);
        assert_eq!(download.stats().2, CANCELLED);
        assert_eq!(download_resume(id.as_ptr()), -1, "nothing left to resume");

        let unknown = c("unknown");
        for command in [download_pause, download_resume, download_cancel] {
            assert_eq!(command(unknown.as_ptr()), -1);
            assert_eq!(command(null), -1);
        }
        let (n, s) = (std::ptr::null_mut(), std::ptr::null_mut());
        assert_eq!(download_get_stats(unknown.as_ptr(), n, n, n, s), -2);
        assert_eq!(download_get_stats(null, n, n, n, s), -1);
        assert_eq!(download_get_stats(id.as_ptr(), n, n, n, s), 0);
    }
}

/// `GetStringUTFChars` hands over the NUL separators of an internal URI as `C0 80`, and on ART an
/// emoji in the same string as plain UTF-8.
#[test]
fn an_internal_network_uri_from_jni_is_enqueued() {
    let _bridge = bridge();
    let id = "jni-uri";
    // Port 1 refuses the connection, so the task fails after it has parsed the URI.
    let fields: [&[u8]; 6] = [
        b"smb://127.0.0.1:1",
        b"share",
        "\u{1F3AC}.mkv".as_bytes(),
        b"",
        b"",
        b"",
    ];
    let uri = std::ffi::CString::new(fields.join(&b"\xC0\x80"[..])).unwrap();
    let destination = std::env::temp_dir().join(format!("tucavr-abi-{}-{id}", std::process::id()));
    let path = c(destination.to_str().unwrap());

    assert_eq!(
        unsafe { download_enqueue(c(id).as_ptr(), uri.as_ptr(), path.as_ptr()) },
        0
    );
    let download = Download { id, destination };

    wait_until("the download", || download.stats().2 == FAILED);
}
