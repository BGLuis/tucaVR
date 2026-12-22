use crate::{cstr_to_string, error_to_c_char, string_to_c_char};

/// Frees the buffer returned by `thumbnail_session_decode`. `len` must match `out_len`.
#[no_mangle]
pub extern "C" fn free_rust_thumbnail_buffer(ptr: *mut u8, len: usize) {
    if ptr.is_null() {
        return;
    }
    unsafe {
        drop(Vec::from_raw_parts(ptr, len, len));
    }
}

/// Converts `ThumbnailImage` into a raw RGBA pointer and out-params (null on failure).
fn write_thumbnail(
    image: Option<core::thumbnail::ThumbnailImage>,
    out_width: *mut u32,
    out_height: *mut u32,
    out_len: *mut usize,
) -> *mut u8 {
    let (ptr, width, height, len) = match image {
        Some(img) => {
            let mut buf = img.rgba;
            buf.shrink_to_fit();
            let len = buf.len();
            let ptr = buf.as_mut_ptr();
            std::mem::forget(buf);
            (ptr, img.width, img.height, len)
        }
        None => (std::ptr::null_mut(), 0, 0, 0),
    };
    unsafe {
        if !out_width.is_null() {
            *out_width = width;
        }
        if !out_height.is_null() {
            *out_height = height;
        }
        if !out_len.is_null() {
            *out_len = len;
        }
    }
    ptr
}

/// Opens a video on an SMB share once and returns a session handle (0 on failure). The same
/// session yields the metadata (`thumbnail_session_metadata`) and the frame
/// (`thumbnail_session_decode`); always release it with `thumbnail_session_close`. BLOCKING
/// (network + container probe), so Kotlin must call it from `Dispatchers.IO`.
#[no_mangle]
pub extern "C" fn smb_thumbnail_open(
    host: *const std::os::raw::c_char,
    port: i32,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    domain: *const std::os::raw::c_char,
    share: *const std::os::raw::c_char,
    path: *const std::os::raw::c_char,
    cancel_token: u64,
) -> u64 {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return 0,
        };
        let share = match cstr_to_string(share) {
            Some(s) => s,
            None => return 0,
        };
        let path = match cstr_to_string(path) {
            Some(s) => s,
            None => return 0,
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        let domain = cstr_to_string(domain).unwrap_or_default();
        protocols::smb::SmbTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            share,
            path,
            username,
            password,
            domain,
        }
    };
    let internal_uri = target.to_internal();
    core::thumbnail::open_session(&internal_uri, cancel_token).unwrap_or(0)
}

/// Same as `smb_thumbnail_open`, for a file on an FTP server.
#[no_mangle]
pub extern "C" fn ftp_thumbnail_open(
    host: *const std::os::raw::c_char,
    port: i32,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    path: *const std::os::raw::c_char,
    cancel_token: u64,
) -> u64 {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return 0,
        };
        let path = match cstr_to_string(path) {
            Some(s) => s,
            None => return 0,
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        protocols::ftp::FtpTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            path,
            username,
            password,
        }
    };
    let internal_uri = target.to_internal();
    core::thumbnail::open_session(&internal_uri, cancel_token).unwrap_or(0)
}

/// Same as `smb_thumbnail_open`, for an SFTP server. `private_key` is the PEM content (not a
/// path, like `start_sftp_playback`); null or empty selects password authentication.
#[no_mangle]
pub extern "C" fn sftp_thumbnail_open(
    host: *const std::os::raw::c_char,
    port: i32,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    private_key: *const std::os::raw::c_char,
    expected_fingerprint: *const std::os::raw::c_char,
    path: *const std::os::raw::c_char,
    cancel_token: u64,
) -> u64 {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return 0,
        };
        let path = match cstr_to_string(path) {
            Some(s) => s,
            None => return 0,
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        let private_key = cstr_to_string(private_key).filter(|s| !s.is_empty());
        let expected_fingerprint = cstr_to_string(expected_fingerprint).filter(|s| !s.is_empty());
        protocols::sftp::SftpTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            path,
            username,
            password,
            private_key,
            expected_fingerprint,
        }
    };
    if target.validate().is_err() {
        return 0;
    }
    let internal_uri = target.to_internal();
    core::thumbnail::open_session(&internal_uri, cancel_token).unwrap_or(0)
}

/// Same as `smb_thumbnail_open`, for a file on an NFS server.
#[no_mangle]
pub extern "C" fn nfs_thumbnail_open(
    host: *const std::os::raw::c_char,
    port: i32,
    export_path: *const std::os::raw::c_char,
    file_path: *const std::os::raw::c_char,
    version: i32,
    cancel_token: u64,
) -> u64 {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return 0,
        };
        let export_path = match cstr_to_string(export_path) {
            Some(s) => s,
            None => return 0,
        };
        let file_path = match cstr_to_string(file_path) {
            Some(s) => s,
            None => return 0,
        };
        protocols::nfs::NfsTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            export_path,
            file_path,
            version: version.clamp(3, 4) as u8,
        }
    };
    let internal_uri = target.to_internal();
    core::thumbnail::open_session(&internal_uri, cancel_token).unwrap_or(0)
}

/// Same as `smb_thumbnail_open`, for a file on a WebDAV server.
#[no_mangle]
pub extern "C" fn webdav_thumbnail_open(
    host: *const std::os::raw::c_char,
    port: i32,
    base_path: *const std::os::raw::c_char,
    file_path: *const std::os::raw::c_char,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    use_https: i32,
    accept_invalid_certs: i32,
    cancel_token: u64,
) -> u64 {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return 0,
        };
        let base_path = match cstr_to_string(base_path) {
            Some(s) => s,
            None => return 0,
        };
        let file_path = match cstr_to_string(file_path) {
            Some(s) => s,
            None => return 0,
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        protocols::webdav::WebdavTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            base_path,
            file_path,
            username,
            password,
            use_https: use_https != 0,
            accept_invalid_certs: accept_invalid_certs != 0,
        }
    };
    let internal_uri = target.to_internal();
    core::thumbnail::open_session(&internal_uri, cancel_token).unwrap_or(0)
}

/// Cancela a geração de um thumbnail de listagem em andamento identificada por `cancel_token`.
#[no_mangle]
pub extern "C" fn cancel_thumbnail_generation(cancel_token: u64) {
    core::thumbnail::cancel_thumbnail_generation(cancel_token);
}

/// Metadata wire string (`media_logic::metadata_wire`) of an open thumbnail session, or null for an
/// unknown handle. Free with `free_rust_string`.
#[no_mangle]
pub extern "C" fn thumbnail_session_metadata(handle: u64) -> *mut std::os::raw::c_char {
    match core::thumbnail::session_metadata_wire(handle) {
        Some(wire) => string_to_c_char(wire),
        None => std::ptr::null_mut(),
    }
}

/// Decodes one RGBA frame (`max_width * max_height * 4` bytes) from an open session. The session stays
/// open (its metadata may now carry a visually detected stereo layout) until `thumbnail_session_close`.
/// BLOCKING. Null on any failure; free the buffer with `free_rust_thumbnail_buffer`.
#[no_mangle]
pub extern "C" fn thumbnail_session_decode(
    handle: u64,
    max_width: u32,
    max_height: u32,
    out_width: *mut u32,
    out_height: *mut u32,
    out_len: *mut usize,
) -> *mut u8 {
    let image = core::thumbnail::decode_session(handle, max_width, max_height);
    write_thumbnail(image, out_width, out_height, out_len)
}

/// Releases a thumbnail session; safe to call after `thumbnail_session_decode` or twice.
#[no_mangle]
pub extern "C" fn thumbnail_session_close(handle: u64) {
    core::thumbnail::close_session(handle);
}

/// Libera o buffer retornado por `smb_generate_thumbnail_strip`/
/// `sftp_generate_thumbnail_strip`. Mesma ressalva de
/// `free_rust_thumbnail_buffer`: `len` precisa ser exatamente o `out_len`
/// devolvido por essas chamadas.
#[no_mangle]
pub extern "C" fn free_rust_thumbnail_strip(ptr: *mut u8, len: usize) {
    if ptr.is_null() {
        return;
    }
    unsafe {
        drop(Vec::from_raw_parts(ptr, len, len));
    }
}

/// Como `write_thumbnail`, mas pra `core::thumbnail::ThumbnailStrip` —
/// `out_count` e o numero de frames concatenados no buffer (a posicao do
/// frame `i` e sempre `(i+1) * interval_secs`, o Kotlin ja sabe
/// `interval_secs` porque foi ele quem pediu).
fn write_thumbnail_strip(
    strip: Option<core::thumbnail::ThumbnailStrip>,
    out_width: *mut u32,
    out_height: *mut u32,
    out_count: *mut usize,
    out_len: *mut usize,
) -> *mut u8 {
    let (ptr, width, height, count, len) = match strip {
        Some(s) => {
            let mut buf = s.rgba;
            buf.shrink_to_fit();
            let len = buf.len();
            let ptr = buf.as_mut_ptr();
            std::mem::forget(buf);
            (ptr, s.width, s.height, s.count, len)
        }
        None => (std::ptr::null_mut(), 0, 0, 0, 0),
    };
    unsafe {
        if !out_width.is_null() {
            *out_width = width;
        }
        if !out_height.is_null() {
            *out_height = height;
        }
        if !out_count.is_null() {
            *out_count = count;
        }
        if !out_len.is_null() {
            *out_len = len;
        }
    }
    ptr
}

/// Generates a thumbnail strip for seekbar preview from an SMB share (see `core::thumbnail::generate_strip`).
/// Same blocking constraints as `smb_thumbnail_open` (call from Dispatchers.IO); free with `free_rust_thumbnail_strip`.
#[no_mangle]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn smb_generate_thumbnail_strip(
    host: *const std::os::raw::c_char,
    port: i32,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    domain: *const std::os::raw::c_char,
    share: *const std::os::raw::c_char,
    path: *const std::os::raw::c_char,
    interval_secs: f32,
    max_width: u32,
    max_height: u32,
    out_width: *mut u32,
    out_height: *mut u32,
    out_count: *mut usize,
    out_len: *mut usize,
) -> *mut u8 {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return write_thumbnail_strip(None, out_width, out_height, out_count, out_len),
        };
        let share = match cstr_to_string(share) {
            Some(s) => s,
            None => return write_thumbnail_strip(None, out_width, out_height, out_count, out_len),
        };
        let path = match cstr_to_string(path) {
            Some(s) => s,
            None => return write_thumbnail_strip(None, out_width, out_height, out_count, out_len),
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        let domain = cstr_to_string(domain).unwrap_or_default();
        protocols::smb::SmbTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            share,
            path,
            username,
            password,
            domain,
        }
    };
    // Experimento (docs/SEEK-NETWORK-STUTTER-NEXT-SESSION.md): antes, `playback_is_active()`
    // recusava a tira inteira se o playback estivesse ativo (duas sessoes MediaCodec
    // concorrentes derrubavam o driver de video). Agora serializa so a JANELA de
    // setup (new+configure+start) via HwDecoder::new_configured_and_started
    // (SESSION_SETUP_LOCK em core/src/decoder.rs), deixando o resto da decodificacao
    // rodar concorrente com o playback principal — precisa validar em hardware real
    // que isso de fato evita o crash antigo antes de considerar definitivo.
    let internal_uri = target.to_internal();
    let strip =
        core::thumbnail::generate_strip(&internal_uri, interval_secs as f64, max_width, max_height);
    write_thumbnail_strip(strip, out_width, out_height, out_count, out_len)
}

/// Generates a thumbnail strip for seekbar preview from an SFTP server.
/// `private_key` is the PEM content (matching `sftp_thumbnail_open`).
#[no_mangle]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn sftp_generate_thumbnail_strip(
    host: *const std::os::raw::c_char,
    port: i32,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    private_key: *const std::os::raw::c_char,
    expected_fingerprint: *const std::os::raw::c_char,
    path: *const std::os::raw::c_char,
    interval_secs: f32,
    max_width: u32,
    max_height: u32,
    out_width: *mut u32,
    out_height: *mut u32,
    out_count: *mut usize,
    out_len: *mut usize,
) -> *mut u8 {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return write_thumbnail_strip(None, out_width, out_height, out_count, out_len),
        };
        let path = match cstr_to_string(path) {
            Some(s) => s,
            None => return write_thumbnail_strip(None, out_width, out_height, out_count, out_len),
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        let private_key = cstr_to_string(private_key).filter(|s| !s.is_empty());
        let expected_fingerprint = cstr_to_string(expected_fingerprint).filter(|s| !s.is_empty());
        protocols::sftp::SftpTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            path,
            username,
            password,
            private_key,
            expected_fingerprint,
        }
    };
    if target.validate().is_err() {
        return write_thumbnail_strip(None, out_width, out_height, out_count, out_len);
    }
    // Ver comentario equivalente em smb_generate_thumbnail_strip acima — experimento,
    // playback_is_active() nao gate mais aqui, SESSION_SETUP_LOCK assume esse papel.
    let internal_uri = target.to_internal();
    let strip =
        core::thumbnail::generate_strip(&internal_uri, interval_secs as f64, max_width, max_height);
    write_thumbnail_strip(strip, out_width, out_height, out_count, out_len)
}

/// Interrompe uma geracao de tira de scrub em andamento (`sftp_generate_thumbnail_strip`/
/// `smb_generate_thumbnail_strip`) — essas chamadas sao sincronas/bloqueantes
/// e um Job.cancel() do lado Kotlin nao as interrompe (ver
/// docs/SEEK-NETWORK-STUTTER-NEXT-SESSION.md). Chamar quando o arrasto do
/// tracker termina (`stopScrubPreview`), pra nao deixar uma geracao orfa
/// competindo por banda/decoder com o playback principal.
#[no_mangle]
pub extern "C" fn cancel_thumbnail_strip_generation() {
    core::thumbnail::cancel_strip_generation();
}

/// Runs `core::metadata::extract` and serializes the result into a wire string
/// (freed with `free_rust_string`), or `"ERROR:<CODE>:<msg>"` on failure. Reused across
/// local and network metadata functions.
fn metadata_to_c_char(internal_uri: &str) -> *mut std::os::raw::c_char {
    match core::metadata::extract(internal_uri) {
        Ok(meta) => string_to_c_char(media_logic::metadata_wire::encode(&meta)),
        Err(e) => error_to_c_char(e),
    }
}

/// T13.1: extrai metadados de midia (container, duracao, bitrate, trilhas)
/// de um arquivo local ou de uma URL http(s):// direta — `core::metadata::extract`
/// despacha por esquema do mesmo jeito que o playback, entao uma unica funcao
/// cobre os dois casos. Chamada BLOQUEANTE (probe de container, sem decodificar
/// frame nenhum) — Kotlin SEMPRE de `Dispatchers.IO`. Retorno DEVE ser
/// liberado com `free_rust_string`.
#[no_mangle]
pub extern "C" fn read_media_metadata(
    path: *const std::os::raw::c_char,
) -> *mut std::os::raw::c_char {
    let path = match unsafe { cstr_to_string(path) } {
        Some(s) => s,
        None => return error_to_c_char("caminho invalido"),
    };
    metadata_to_c_char(&path)
}

/// Reads media metadata from an SMB share.
#[no_mangle]
pub extern "C" fn smb_read_metadata(
    host: *const std::os::raw::c_char,
    port: i32,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    domain: *const std::os::raw::c_char,
    share: *const std::os::raw::c_char,
    path: *const std::os::raw::c_char,
) -> *mut std::os::raw::c_char {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return error_to_c_char("host invalido"),
        };
        let share = match cstr_to_string(share) {
            Some(s) => s,
            None => return error_to_c_char("share invalido"),
        };
        let path = match cstr_to_string(path) {
            Some(s) => s,
            None => return error_to_c_char("caminho invalido"),
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        let domain = cstr_to_string(domain).unwrap_or_default();
        protocols::smb::SmbTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            share,
            path,
            username,
            password,
            domain,
        }
    };
    metadata_to_c_char(&target.to_internal())
}

/// Mesma logica de `read_media_metadata`, para um arquivo num servidor FTP.
#[no_mangle]
pub extern "C" fn ftp_read_metadata(
    host: *const std::os::raw::c_char,
    port: i32,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    path: *const std::os::raw::c_char,
) -> *mut std::os::raw::c_char {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return error_to_c_char("host invalido"),
        };
        let path = match cstr_to_string(path) {
            Some(s) => s,
            None => return error_to_c_char("caminho invalido"),
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        protocols::ftp::FtpTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            path,
            username,
            password,
        }
    };
    metadata_to_c_char(&target.to_internal())
}

/// Reads media metadata from an SFTP server.
/// `private_key` is the PEM content (matching `sftp_thumbnail_open`).
#[no_mangle]
pub extern "C" fn sftp_read_metadata(
    host: *const std::os::raw::c_char,
    port: i32,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    private_key: *const std::os::raw::c_char,
    expected_fingerprint: *const std::os::raw::c_char,
    path: *const std::os::raw::c_char,
) -> *mut std::os::raw::c_char {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return error_to_c_char("host invalido"),
        };
        let path = match cstr_to_string(path) {
            Some(s) => s,
            None => return error_to_c_char("caminho invalido"),
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        let private_key = cstr_to_string(private_key).filter(|s| !s.is_empty());
        let expected_fingerprint = cstr_to_string(expected_fingerprint).filter(|s| !s.is_empty());
        protocols::sftp::SftpTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            path,
            username,
            password,
            private_key,
            expected_fingerprint,
        }
    };
    if target.validate().is_err() {
        return error_to_c_char("credenciais SFTP invalidas");
    }
    metadata_to_c_char(&target.to_internal())
}

/// Same as `read_media_metadata`, for a file on an NFS server.
#[no_mangle]
pub extern "C" fn nfs_read_metadata(
    host: *const std::os::raw::c_char,
    port: i32,
    export_path: *const std::os::raw::c_char,
    file_path: *const std::os::raw::c_char,
    version: i32,
) -> *mut std::os::raw::c_char {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return error_to_c_char("host invalido"),
        };
        let export_path = match cstr_to_string(export_path) {
            Some(s) => s,
            None => return error_to_c_char("export invalido"),
        };
        let file_path = match cstr_to_string(file_path) {
            Some(s) => s,
            None => return error_to_c_char("caminho invalido"),
        };
        protocols::nfs::NfsTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            export_path,
            file_path,
            version: version.clamp(3, 4) as u8,
        }
    };
    metadata_to_c_char(&target.to_internal())
}

/// Same as `read_media_metadata`, for a file on a WebDAV server.
#[no_mangle]
pub extern "C" fn webdav_read_metadata(
    host: *const std::os::raw::c_char,
    port: i32,
    base_path: *const std::os::raw::c_char,
    file_path: *const std::os::raw::c_char,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    use_https: i32,
    accept_invalid_certs: i32,
) -> *mut std::os::raw::c_char {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return error_to_c_char("host invalido"),
        };
        let base_path = match cstr_to_string(base_path) {
            Some(s) => s,
            None => return error_to_c_char("base_path invalido"),
        };
        let file_path = match cstr_to_string(file_path) {
            Some(s) => s,
            None => return error_to_c_char("caminho invalido"),
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        protocols::webdav::WebdavTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            base_path,
            file_path,
            username,
            password,
            use_https: use_https != 0,
            accept_invalid_certs: accept_invalid_certs != 0,
        }
    };
    metadata_to_c_char(&target.to_internal())
}
