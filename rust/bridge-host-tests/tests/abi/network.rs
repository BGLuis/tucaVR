use crate::ffi::*;
use crate::harness::*;
use crate::http_server::{not_found, ok, serve, Response};
use core::fake;
use std::os::raw::c_char;

pub fn smb_uri(host: &str, port: u16, path: &str) -> String {
    protocols::smb::SmbTarget {
        host: host.into(),
        port,
        share: "Videos".into(),
        path: path.into(),
        username: "user".into(),
        password: "pw".into(),
        domain: "WG".into(),
    }
    .to_internal()
}

pub fn ftp_uri(host: &str, port: u16, path: &str) -> String {
    protocols::ftp::FtpTarget {
        host: host.into(),
        port,
        path: path.into(),
        username: "user".into(),
        password: "pw".into(),
    }
    .to_internal()
}

pub fn sftp_uri(host: &str, port: u16, path: &str) -> String {
    protocols::sftp::SftpTarget {
        host: host.into(),
        port,
        path: path.into(),
        username: "user".into(),
        password: "pw".into(),
        private_key: None,
        expected_fingerprint: Some("SHA256:x".into()),
    }
    .to_internal()
}

pub fn nfs_uri(host: &str, port: u16, path: &str) -> String {
    protocols::nfs::NfsTarget {
        host: host.into(),
        port,
        export_path: "/dav".into(),
        file_path: path.into(),
        version: 3,
    }
    .to_internal()
}

pub fn webdav_uri(host: &str, port: u16, path: &str) -> String {
    protocols::webdav::WebdavTarget {
        host: host.into(),
        port,
        base_path: "/dav".into(),
        file_path: path.into(),
        username: "user".into(),
        password: "pw".into(),
        use_https: false,
        accept_invalid_certs: true,
    }
    .to_internal()
}

fn start_smb(host: *const c_char, path: &str) {
    let (s, f, u, p, d) = (c("Videos"), c(path), c("user"), c("pw"), c("WG"));
    unsafe {
        start_smb_playback(
            host,
            -5,
            s.as_ptr(),
            f.as_ptr(),
            u.as_ptr(),
            p.as_ptr(),
            d.as_ptr(),
            7.5,
        )
    }
}

fn start_ftp(host: *const c_char, path: &str) {
    let (f, u, p) = (c(path), c("user"), c("pw"));
    unsafe { start_ftp_playback(host, 21, f.as_ptr(), u.as_ptr(), p.as_ptr(), 7.5) }
}

fn start_sftp(host: *const c_char, path: &str) {
    let (f, u, p, k, fp) = (c(path), c("user"), c("pw"), c(""), c("SHA256:x"));
    unsafe {
        start_sftp_playback(
            host,
            99_999,
            f.as_ptr(),
            u.as_ptr(),
            p.as_ptr(),
            k.as_ptr(),
            fp.as_ptr(),
            7.5,
        )
    }
}

fn start_nfs(host: *const c_char, path: &str) {
    let (e, f) = (c("/dav"), c(path));
    unsafe { start_nfs_playback(host, 2049, e.as_ptr(), f.as_ptr(), 3, 7.5) }
}

fn start_webdav(host: *const c_char, path: &str) {
    let (b, f, u, p) = (c("/dav"), c(path), c("user"), c("pw"));
    unsafe {
        start_webdav_playback(
            host,
            8080,
            b.as_ptr(),
            f.as_ptr(),
            u.as_ptr(),
            p.as_ptr(),
            0,
            1,
            7.5,
        )
    }
}

pub type Start = fn(*const c_char, &str);
pub type Uri = fn(&str) -> String;

pub const PROTOCOLS: [(&str, Start, Uri); 5] = [
    ("SMB", start_smb, |path| smb_uri("nas", 1, path)),
    ("FTP", start_ftp, |path| ftp_uri("nas", 21, path)),
    ("SFTP", start_sftp, |path| sftp_uri("nas", 65_535, path)),
    ("NFS", start_nfs, |path| nfs_uri("nas", 2049, path)),
    ("WebDAV", start_webdav, |path| webdav_uri("nas", 8080, path)),
];

#[test]
fn network_playback_follows_the_same_steps_as_local_playback() {
    let _bridge = bridge();
    let host = c("nas");
    unsafe { set_subtitle_offset_ms(90) };
    for (name, start, uri) in PROTOCOLS {
        fake::clear();
        start(host.as_ptr(), "sbs-24fps.mkv");
        wait_idle();
        assert_eq!(
            fake::calls(),
            [
                "strip.cancel()".to_string(),
                "primary.stop()".to_string(),
                "primary.set_preferred_subtitle_language()".to_string(),
                "primary.select_audio_track(0)".to_string(),
                "primary.set_speed(1)".to_string(),
                "primary.set_subtitle_offset_ms(90)".to_string(),
                format!("primary.load_at({},7.5)", uri("sbs-24fps.mkv")),
            ],
            "{name}"
        );
        assert_eq!(unsafe { get_3d_mode() }, 1, "{name}");
        assert_eq!(target_refresh_rate(), 72.0, "{name}");
        assert_eq!(fake::logs().len(), 2, "{name}");
        for (level, text) in fake::logs() {
            assert_eq!(level, 4, "{name}");
            assert!(!text.contains("pw"), "{name} logs the password: {text}");
        }
    }
}

#[test]
fn a_failed_network_load_is_reported() {
    let _bridge = bridge();
    let host = c("nas");
    for (name, start, _) in PROTOCOLS {
        start(host.as_ptr(), "sbs-24fps.mkv");
        wait_idle();
        assert_eq!(target_refresh_rate(), 72.0, "{name}");
        unsafe { quality_controller_set_manual_level(3) };
        start(host.as_ptr(), "fail.mkv");
        wait_idle();
        assert_eq!(unsafe { get_3d_mode() }, 0, "{name}");
        assert_eq!(unsafe { quality_controller_get_level() }, 1, "{name}");
        assert_eq!(
            take(unsafe { take_last_playback_error() }).as_deref(),
            Some("\"open failed\""),
            "{name}"
        );
        assert_eq!(target_refresh_rate(), 90.0, "{name}");
        assert_eq!(fake::logs().last().unwrap().0, 6, "{name}");
    }
}

#[test]
fn a_newer_command_drops_a_queued_network_load() {
    let _bridge = bridge();
    let host = c("nas");
    for (name, start, _) in PROTOCOLS {
        fake::clear();
        play_blocked();
        start(host.as_ptr(), "queued.mkv");
        unsafe { stop_video_playback() };
        fake::open_gate();
        wait_idle();
        assert!(
            !fake::calls().iter().any(|call| call.contains("queued")),
            "{name}"
        );
    }
}

#[test]
fn network_playback_needs_a_host() {
    let _bridge = bridge();
    for (_, start, _) in PROTOCOLS {
        start(std::ptr::null(), "a.mkv");
    }
    wait_idle();
    assert_eq!(fake::calls(), ["strip.cancel()"; 5]);
}

#[test]
fn sftp_without_credentials_is_refused_before_loading() {
    let _bridge = bridge();
    let (h, f, u) = (c("nas"), c("a.mkv"), c("user"));
    let n = std::ptr::null();
    unsafe {
        start_sftp_playback(h.as_ptr(), 22, f.as_ptr(), u.as_ptr(), n, n, n, 0.0);
        wait_idle();
        assert!(take(take_last_playback_error()).is_some());
    }
    assert!(!fake::calls().iter().any(|call| call.contains("load_at")));
}

/// Every listing and scan against `host:port`, with the folder `dir`.
fn list_all(host: *const c_char, port: i32, dir: &str) -> Vec<String> {
    let (u, p, d, s) = (c("user"), c("pw"), c("WG"), c("Videos"));
    let (k, fp, b, dir) = (c(""), c("SHA256:x"), c("/dav"), c(dir));
    let (u, p, d, s) = (u.as_ptr(), p.as_ptr(), d.as_ptr(), s.as_ptr());
    let (k, fp, b, dir) = (k.as_ptr(), fp.as_ptr(), b.as_ptr(), dir.as_ptr());
    unsafe {
        [
            smb_list_shares(host, port, u, p, d),
            smb_list_directory(host, port, u, p, d, s, dir),
            smb_scan_folder_has_media(host, port, u, p, d, s, dir, 0),
            ftp_list_directory(host, port, u, p, dir),
            ftp_scan_folder_has_media(host, port, u, p, dir, 0),
            sftp_list_directory(host, port, u, p, k, fp, dir),
            sftp_scan_folder_has_media(host, port, u, p, k, fp, dir, 0),
            sftp_probe_host_key(host, port),
            nfs_list_directory(host, port, b, dir, 3),
            nfs_scan_folder_has_media(host, port, b, dir, 3, 0),
            nfs_list_exports(host, port),
            webdav_list_directory(host, port, b, dir, u, p, 0, 0),
            webdav_scan_folder_has_media(host, port, b, dir, u, p, 0, 0, 0),
        ]
        .map(|wire| take(wire).unwrap())
        .to_vec()
    }
}

#[test]
fn listings_return_a_coded_error_when_they_cannot_run() {
    let _bridge = bridge();
    unsafe { set_network_connect_timeout_secs(2) };
    for wire in list_all(std::ptr::null(), 1, "") {
        assert_eq!(wire, "ERROR:UNKNOWN:host invalido");
    }
    // Port 1 on loopback refuses the connection.
    let mut wires = list_all(c("127.0.0.1").as_ptr(), 1, "");
    // The WebDAV scan skips folders it cannot list, then assumes there is media.
    assert_eq!(wires.pop().unwrap(), "1\t0");
    for wire in wires {
        assert!(wire.starts_with("ERROR:UNREACHABLE:"), "{wire}");
    }
    unsafe {
        set_network_connect_timeout_secs(10);
        let n = std::ptr::null();
        for wire in [
            dlna_get_device_description(n),
            dlna_browse_directory(n, n, 0, 1),
            hls_probe_variants(n),
            dash_probe_representations(n),
            probe_http_url(n),
        ] {
            assert!(take(wire).unwrap().starts_with("ERROR:"));
        }
    }
}

#[test]
fn closing_pooled_sessions_accepts_any_server() {
    let _bridge = bridge();
    let host = c("nas");
    unsafe {
        for close in [
            smb_close_pooled_sessions,
            sftp_close_pooled_sessions,
            ftp_close_pooled_sessions,
            nfs_close_pooled_sessions,
        ] {
            close(std::ptr::null(), 1);
            close(host.as_ptr(), 70_000);
        }
    }
}

#[test]
fn the_connect_timeout_is_shared_with_the_clients() {
    let _bridge = bridge();
    unsafe {
        let before = get_network_connect_timeout_secs();
        set_network_connect_timeout_secs(7);
        assert_eq!(get_network_connect_timeout_secs(), 7);
        assert_eq!(protocols::get_connect_timeout_secs(), 7);
        set_network_connect_timeout_secs(before);
    }
}

const DEVICE: &str = r#"<?xml version="1.0"?>
<root xmlns="urn:schemas-upnp-org:device-1-0"><device>
<deviceType>urn:schemas-upnp-org:device:MediaServer:1</deviceType>
<friendlyName>Living room</friendlyName>
<iconList><icon><url>/icon.png</url></icon></iconList>
<serviceList><service>
<serviceType>urn:schemas-upnp-org:service:ContentDirectory:1</serviceType>
<controlURL>/ctl</controlURL>
</service></serviceList></device></root>"#;

const BROWSE: &str = r#"<?xml version="1.0"?>
<s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/"><s:Body><u:BrowseResponse xmlns:u="urn:schemas-upnp-org:service:ContentDirectory:1"><Result>&lt;DIDL-Lite&gt;&lt;container id="1"&gt;&lt;dc:title&gt;Movies&lt;/dc:title&gt;&lt;/container&gt;&lt;item id="2"&gt;&lt;dc:title&gt;Clip&lt;/dc:title&gt;&lt;res size="10" duration="00:01:30.5" resolution="1920x1080"&gt;http://nas/2.mp4&lt;/res&gt;&lt;/item&gt;&lt;/DIDL-Lite&gt;</Result></u:BrowseResponse></s:Body></s:Envelope>"#;

const HLS: &str = "#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=800000,RESOLUTION=640x360,CODECS=\"avc1\"\nlow.m3u8\n#EXT-X-STREAM-INF:BANDWIDTH=64000\naudio.m3u8\n";

const DASH: &str = r#"<?xml version="1.0"?>
<MPD xmlns="urn:mpeg:dash:schema:mpd:2011" type="static" mediaPresentationDuration="PT10S"><Period>
<AdaptationSet mimeType="video/mp4"><SegmentTemplate media="$RepresentationID$-$Number$.m4s" initialization="$RepresentationID$.mp4" duration="2" timescale="1" startNumber="1"/>
<Representation id="v1" bandwidth="500000" width="1280" height="720" codecs="avc1"/>
</AdaptationSet></Period></MPD>"#;

const DAV_ROOT: &str = r#"<?xml version="1.0"?>
<d:multistatus xmlns:d="DAV:">
<d:response><d:href>/dav/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>
<d:response><d:href>/dav/Sub/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>
<d:response><d:href>/dav/clip.mp4</d:href><d:propstat><d:prop><d:resourcetype/><d:getcontentlength>42</d:getcontentlength></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>
</d:multistatus>"#;

fn media_server() -> u16 {
    serve(|_, path| match path {
        "/device.xml" => ok(DEVICE),
        "/ctl" => ok(BROWSE),
        "/master.m3u8" => ok(HLS),
        "/manifest.mpd" => ok(DASH),
        "/dav/" => Response {
            status: "207 Multi-Status",
            ..ok(DAV_ROOT)
        },
        "/seekable" => Response {
            headers: "Accept-Ranges: bytes\r\n".to_string(),
            ..ok("0123456789")
        },
        _ => not_found(),
    })
}

#[test]
fn http_based_probes_keep_their_wire_format() {
    let _bridge = bridge();
    let port = media_server();
    let base = format!("http://127.0.0.1:{port}");
    let at = |path: &str| c(&format!("{base}{path}"));
    unsafe {
        assert_eq!(
            take(dlna_get_device_description(at("/device.xml").as_ptr())).unwrap(),
            format!("OK\tLiving room\t{base}/ctl\t{base}/icon.png")
        );
        assert_eq!(
            take(dlna_browse_directory(
                at("/ctl").as_ptr(),
                std::ptr::null(),
                0,
                10
            ))
            .unwrap(),
            "1\tMovies\t1\t\t-1\t\t\t\n2\tClip\t0\thttp://nas/2.mp4\t10\t90.50\t1920x1080\t"
        );
        assert_eq!(
            take(hls_probe_variants(at("/master.m3u8").as_ptr())).unwrap(),
            format!(
                "0\t64000\tauto\t\t{base}/audio.m3u8\n1\t800000\t640x360\tavc1\t{base}/low.m3u8"
            )
        );
        assert_eq!(
            take(dash_probe_representations(at("/manifest.mpd").as_ptr())).unwrap(),
            "0\t500000\t1280x720\tavc1\tv1"
        );
        assert_eq!(
            take(probe_http_url(at("/seekable").as_ptr())).unwrap(),
            "OK\t1\t10"
        );
        for missing in [
            dlna_get_device_description(at("/x").as_ptr()),
            dlna_browse_directory(at("/x").as_ptr(), std::ptr::null(), 0, 10),
            hls_probe_variants(at("/x").as_ptr()),
            dash_probe_representations(at("/x").as_ptr()),
            probe_http_url(at("/x").as_ptr()),
        ] {
            let wire = take(missing).unwrap();
            assert!(wire.starts_with("ERROR:") && wire.contains("404"), "{wire}");
        }
    }
}

#[test]
fn webdav_listing_and_folder_scan() {
    let _bridge = bridge();
    let port = i32::from(media_server());
    let (h, b, u, p) = (c("127.0.0.1"), c("/dav"), c("user"), c("pw"));
    let (h, b, u, p) = (h.as_ptr(), b.as_ptr(), u.as_ptr(), p.as_ptr());
    let root = std::ptr::null();
    unsafe {
        let mut lines: Vec<String> = take(webdav_list_directory(h, port, b, root, u, p, 0, 0))
            .unwrap()
            .lines()
            .map(String::from)
            .collect();
        lines.sort();
        assert_eq!(lines, ["Sub\t1\t0\t0", "clip.mp4\t0\t42\t0"]);
        assert_eq!(
            take(webdav_scan_folder_has_media(
                h, port, b, root, u, p, 0, 0, 0
            ))
            .unwrap(),
            "1\t1"
        );
        // A cancelled scan does not know, so it assumes media and says it is incomplete.
        cancel_folder_scan(55);
        assert_eq!(
            take(webdav_scan_folder_has_media(
                h, port, b, root, u, p, 0, 0, 55
            ))
            .unwrap(),
            "1\t0"
        );
    }
}
