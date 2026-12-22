use crate::ffi::*;
use crate::harness::*;
use crate::network::{ftp_uri, nfs_uri, sftp_uri, smb_uri, webdav_uri};
use core::fake;

const TOKEN: u64 = 0xDEAD_BEEF_0000_0001;

/// Opens the same file through every protocol; `path` picks the outcome in the fake.
fn open_all(path: &str) -> Vec<u64> {
    let (h, u, p, d, s) = (c("nas"), c("user"), c("pw"), c("WG"), c("Videos"));
    let (key, fp, base, file) = (c(""), c("SHA256:x"), c("/dav"), c(path));
    unsafe {
        vec![
            smb_thumbnail_open(
                h.as_ptr(),
                445,
                u.as_ptr(),
                p.as_ptr(),
                d.as_ptr(),
                s.as_ptr(),
                file.as_ptr(),
                TOKEN,
            ),
            ftp_thumbnail_open(h.as_ptr(), 21, u.as_ptr(), p.as_ptr(), file.as_ptr(), TOKEN),
            sftp_thumbnail_open(
                h.as_ptr(),
                22,
                u.as_ptr(),
                p.as_ptr(),
                key.as_ptr(),
                fp.as_ptr(),
                file.as_ptr(),
                TOKEN,
            ),
            nfs_thumbnail_open(h.as_ptr(), 2049, base.as_ptr(), file.as_ptr(), 3, TOKEN),
            webdav_thumbnail_open(
                h.as_ptr(),
                8080,
                base.as_ptr(),
                file.as_ptr(),
                u.as_ptr(),
                p.as_ptr(),
                0,
                1,
                TOKEN,
            ),
        ]
    }
}

fn uris(path: &str) -> [String; 5] {
    [
        smb_uri("nas", 445, path),
        ftp_uri("nas", 21, path),
        sftp_uri("nas", 22, path),
        nfs_uri("nas", 2049, path),
        webdav_uri("nas", 8080, path),
    ]
}

#[test]
fn every_protocol_opens_its_own_target() {
    let _bridge = bridge();
    assert_eq!(open_all("a.mkv"), [core::thumbnail::SESSION_ID; 5]);
    assert_eq!(
        fake::calls(),
        uris("a.mkv").map(|uri| format!("thumbnail.open({uri},{TOKEN})"))
    );
    assert_eq!(open_all("fail.mkv"), [0; 5]);
}

#[test]
fn opening_without_a_host_fails_without_reaching_core() {
    let _bridge = bridge();
    let n = std::ptr::null();
    unsafe {
        assert_eq!(smb_thumbnail_open(n, 1, n, n, n, n, n, 0), 0);
        assert_eq!(ftp_thumbnail_open(n, 1, n, n, n, 0), 0);
        assert_eq!(sftp_thumbnail_open(n, 1, n, n, n, n, n, 0), 0);
        assert_eq!(nfs_thumbnail_open(n, 1, n, n, 3, 0), 0);
        assert_eq!(webdav_thumbnail_open(n, 1, n, n, n, n, 0, 0, 0), 0);
    }
    assert!(fake::calls().is_empty());
}

#[test]
fn a_session_yields_metadata_and_a_frame() {
    let _bridge = bridge();
    let id = core::thumbnail::SESSION_ID;
    let (mut width, mut height, mut len) = (9, 9, 9);
    unsafe {
        assert_eq!(take(thumbnail_session_metadata(id)).unwrap(), "F\tsession");
        assert_eq!(take(thumbnail_session_metadata(1)), None);
        let frame = thumbnail_session_decode(id, 320, 180, &mut width, &mut height, &mut len);
        assert_eq!((width, height, len), (2, 1, 8));
        assert_eq!(
            std::slice::from_raw_parts(frame, len),
            [0, 1, 2, 3, 4, 5, 6, 7]
        );
        free_rust_thumbnail_buffer(frame, len);
        free_rust_thumbnail_buffer(std::ptr::null_mut(), 0);
        assert!(thumbnail_session_decode(1, 320, 180, &mut width, &mut height, &mut len).is_null());
        assert_eq!((width, height, len), (0, 0, 0));
        thumbnail_session_close(id);
        cancel_thumbnail_generation(TOKEN);
        cancel_thumbnail_strip_generation();
    }
    assert_eq!(
        fake::calls(),
        [
            format!("thumbnail.decode({id},320,180)"),
            "thumbnail.decode(1,320,180)".to_string(),
            format!("thumbnail.close({id})"),
            format!("thumbnail.cancel({TOKEN})"),
            "strip.cancel()".to_string()
        ]
    );
}

#[test]
fn scrub_strips_report_count_size_and_length() {
    let _bridge = bridge();
    let (h, u, p, d, s) = (c("nas"), c("user"), c("pw"), c("WG"), c("Videos"));
    let (key, fp) = (c(""), c("SHA256:x"));
    let run = |smb: bool, host: *const _, path: &str| unsafe {
        let path = c(path);
        let (mut width, mut height, mut count, mut len) = (9, 9, 9, 9);
        let ptr = if smb {
            smb_generate_thumbnail_strip(
                host,
                445,
                u.as_ptr(),
                p.as_ptr(),
                d.as_ptr(),
                s.as_ptr(),
                path.as_ptr(),
                2.5,
                160,
                90,
                &mut width,
                &mut height,
                &mut count,
                &mut len,
            )
        } else {
            sftp_generate_thumbnail_strip(
                host,
                22,
                u.as_ptr(),
                p.as_ptr(),
                key.as_ptr(),
                fp.as_ptr(),
                path.as_ptr(),
                2.5,
                160,
                90,
                &mut width,
                &mut height,
                &mut count,
                &mut len,
            )
        };
        let found = !ptr.is_null();
        free_rust_thumbnail_strip(ptr, len);
        (found, width, height, count, len)
    };
    for smb in [true, false] {
        assert_eq!(run(smb, h.as_ptr(), "a.mkv"), (true, 2, 1, 3, 24));
        assert_eq!(run(smb, h.as_ptr(), "fail.mkv"), (false, 0, 0, 0, 0));
        assert_eq!(run(smb, std::ptr::null(), "a.mkv"), (false, 0, 0, 0, 0));
    }
    let generate = |uri: String| format!("strip.generate({uri},2.5,160,90)");
    assert_eq!(
        fake::calls(),
        [
            generate(smb_uri("nas", 445, "a.mkv")),
            generate(smb_uri("nas", 445, "fail.mkv")),
            generate(sftp_uri("nas", 22, "a.mkv")),
            generate(sftp_uri("nas", 22, "fail.mkv")),
        ]
    );
}

#[test]
fn metadata_is_read_from_every_kind_of_source() {
    let _bridge = bridge();
    let read_all = |path: &str| {
        let (h, u, p, d, s) = (c("nas"), c("user"), c("pw"), c("WG"), c("Videos"));
        let (key, fp, base, file) = (c(""), c("SHA256:x"), c("/dav"), c(path));
        unsafe {
            [
                read_media_metadata(file.as_ptr()),
                smb_read_metadata(
                    h.as_ptr(),
                    445,
                    u.as_ptr(),
                    p.as_ptr(),
                    d.as_ptr(),
                    s.as_ptr(),
                    file.as_ptr(),
                ),
                ftp_read_metadata(h.as_ptr(), 21, u.as_ptr(), p.as_ptr(), file.as_ptr()),
                sftp_read_metadata(
                    h.as_ptr(),
                    22,
                    u.as_ptr(),
                    p.as_ptr(),
                    key.as_ptr(),
                    fp.as_ptr(),
                    file.as_ptr(),
                ),
                nfs_read_metadata(h.as_ptr(), 2049, base.as_ptr(), file.as_ptr(), 3),
                webdav_read_metadata(
                    h.as_ptr(),
                    8080,
                    base.as_ptr(),
                    file.as_ptr(),
                    u.as_ptr(),
                    p.as_ptr(),
                    0,
                    1,
                ),
            ]
            .map(|wire| take(wire).unwrap())
        }
    };
    let expected = media_logic::metadata_wire::encode(&core::metadata::extract("a.mkv").unwrap());
    fake::clear();
    assert_eq!(read_all("a.mkv"), std::array::from_fn(|_| expected.clone()));
    let mut calls = vec!["metadata.extract(a.mkv)".to_string()];
    calls.extend(uris("a.mkv").map(|uri| format!("metadata.extract({uri})")));
    assert_eq!(fake::calls(), calls);
    for wire in read_all("fail.mkv") {
        assert!(wire.starts_with("ERROR:") && wire.ends_with(":probe failed"));
    }
    let n = std::ptr::null();
    unsafe {
        for wire in [
            read_media_metadata(n),
            smb_read_metadata(n, 1, n, n, n, n, n),
            ftp_read_metadata(n, 1, n, n, n),
            sftp_read_metadata(n, 1, n, n, n, n, n),
            nfs_read_metadata(n, 1, n, n, 3),
            webdav_read_metadata(n, 1, n, n, n, n, 0, 0),
        ] {
            assert!(take(wire).unwrap().starts_with("ERROR:"));
        }
    }
}
