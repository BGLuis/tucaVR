use crate::settings::{
    apply_screen_mode_after_load, reset_3d_mode, reset_quality_for_new_video,
    set_quality_content_fps,
};
use crate::{
    apply_playback_preferences_before_load, begin_player_command,
    clear_network_source_after_failed_load, cstr_to_string, error_to_c_char,
    is_latest_player_command, log, set_last_playback_error, spawn_loading, string_to_c_char,
    CONTROLLER, PRIMARY_INDEX,
};
use media_logic::player_handles::PRIMARY_HANDLE;

/// T6.4: inicia playback de um arquivo via SMB. Recebe host/share/caminho/
/// credenciais como parametros SEPARADOS (nunca uma URI unica com a senha
/// embutida cruzando a fronteira JNI) — o Kotlin resolve as credenciais
/// salvas em `EncryptedSharedPreferences` (ver `SmbCredentialStore.kt`) e
/// chama isto na hora de tocar, sem nunca montar uma string
/// `smb://user:pass@host/...` em nenhum lugar persistido (doc, secao 6,
/// aviso "Credenciais"). A URI interna com credenciais (ver
/// `protocols::smb::uri`) so existe depois disso, dentro da memoria do
/// processo Rust (`PlaybackController::current_path`), nunca logada por
/// inteiro nem devolvida ao Kotlin.
#[no_mangle]
pub extern "C" fn start_smb_playback(
    host: *const std::os::raw::c_char,
    port: i32,
    share: *const std::os::raw::c_char,
    path: *const std::os::raw::c_char,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    domain: *const std::os::raw::c_char,
    start_time_sec: f32,
) {
    // Cancela qualquer geracao de scrub-strip em andamento ANTES de despachar o load —
    // reduz a janela em que generate_strip_hw pode disputar SESSION_SETUP_LOCK com o setup
    // do decoder principal (decoder.rs:8-17, achado real em hardware Quest 3). Chamado aqui,
    // sincronamente na thread que recebeu o JNI, pra sinalizar o mais cedo possivel.
    core::thumbnail::cancel_strip_generation();
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return,
        };
        let share = match cstr_to_string(share) {
            Some(s) => s,
            None => return,
        };
        let path = match cstr_to_string(path) {
            Some(s) => s,
            None => return,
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

    let seq = begin_player_command(PRIMARY_HANDLE, true);
    spawn_loading(move || {
        let internal_uri = target.to_internal();
        unsafe {
            log(
                4,
                &format!(
                    "Loading SMB video: {}",
                    protocols::smb::redact(&internal_uri)
                ),
            );
        }

        if let Ok(mut controller) = CONTROLLER.lock() {
            if !is_latest_player_command(PRIMARY_INDEX, seq) {
                return;
            }
            reset_3d_mode();
            reset_quality_for_new_video();
            controller.stop();
            apply_playback_preferences_before_load(&mut controller);
            if let Err(e) = controller.load_at(&internal_uri, f64::from(start_time_sec)) {
                unsafe {
                    log(6, &format!("Error loading SMB video: {:?}", e));
                }
                set_last_playback_error(format!("{:?}", e));
                set_quality_content_fps(0.0);
                clear_network_source_after_failed_load(PRIMARY_HANDLE, seq);
            } else {
                apply_screen_mode_after_load(&controller);
                set_quality_content_fps(controller.video_fps());
                unsafe {
                    log(4, "SMB video loaded successfully!");
                }
            }
        }
    });
}

/// T6.1/T6.4: lista os shares de um servidor. Tambem serve como "testar
/// conexao"/"status de conexao" da UI — se isto tem sucesso, autenticacao e
/// conectividade estao OK. Chamada BLOQUEANTE (I/O de rede sincrono) —
/// Kotlin deve chamar isto de uma coroutine em `Dispatchers.IO`, nunca da UI
/// thread. Retorna as shares separadas por `\n`, ou `"ERROR:<CODE>:<mensagem>"`.
#[no_mangle]
pub extern "C" fn smb_list_shares(
    host: *const std::os::raw::c_char,
    port: i32,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    domain: *const std::os::raw::c_char,
) -> *mut std::os::raw::c_char {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return error_to_c_char("host invalido"),
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        let domain = cstr_to_string(domain).unwrap_or_default();
        protocols::smb::SmbTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            share: String::new(),
            path: String::new(),
            username,
            password,
            domain,
        }
    };

    match protocols::smb::list_shares(&target) {
        Ok(shares) => string_to_c_char(shares.join("\n")),
        Err(e) => error_to_c_char(e),
    }
}

/// T6.1/T6.4: lista um diretorio dentro de um share (navegacao do file
/// browser SMB). `path` vazio = raiz do share. Chamada BLOQUEANTE, mesma
/// ressalva de `smb_list_shares`. Cada linha do retorno e
/// `nome\t{0|1}\ttamanho` (1 = diretorio), ou `"ERROR:<CODE>:<mensagem>"`.
#[no_mangle]
pub extern "C" fn smb_list_directory(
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
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        let domain = cstr_to_string(domain).unwrap_or_default();
        protocols::smb::SmbTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            share,
            path: String::new(),
            username,
            password,
            domain,
        }
    };
    let path = unsafe { cstr_to_string(path).unwrap_or_default() };

    match protocols::smb::list_directory(&target, &path) {
        Ok(entries) => {
            let lines: Vec<String> = entries
                .into_iter()
                .map(|e| {
                    format!(
                        "{}\t{}\t{}\t{}",
                        e.name,
                        if e.is_dir { 1 } else { 0 },
                        e.size,
                        e.mtime
                    )
                })
                .collect();
            string_to_c_char(lines.join("\n"))
        }
        Err(e) => error_to_c_char(e),
    }
}

// A JNI scan cannot see its coroutine being cancelled; Kotlin forwards the cancellation through
// `cancel_folder_scan` with the token it passed to the scan.
static FOLDER_SCAN_CANCELS: std::sync::LazyLock<media_logic::cancel_registry::CancelRegistry> =
    std::sync::LazyLock::new(|| {
        media_logic::cancel_registry::CancelRegistry::new(std::time::Duration::from_secs(60))
    });

fn folder_scan_to_wire(
    cancel_token: u64,
    scan: impl FnOnce(
        media_logic::session::InterruptHandle,
    ) -> Result<protocols::folder_scan::ScanResult, String>,
) -> *mut std::os::raw::c_char {
    let guard = FOLDER_SCAN_CANCELS.register(cancel_token);
    match scan(guard.handle().clone()) {
        Ok(result) => string_to_c_char(format!(
            "{}\t{}",
            result.has_media as i32, result.completed_fully as i32
        )),
        Err(e) => error_to_c_char(e),
    }
}

/// Stops the `*_scan_folder_has_media` call running under `cancel_token`, or the next one to
/// start with it. Token `0` is never cancelled.
#[no_mangle]
pub extern "C" fn cancel_folder_scan(cancel_token: u64) {
    FOLDER_SCAN_CANCELS.cancel(cancel_token);
}

/// Poda de pastas vazias (rede) — varredura recursiva "esta pasta tem alguma midia
/// reproduzivel?" (ver `protocols::smb::scan_has_media`/`protocols::folder_scan`), UMA
/// conexao para toda a subarvore, sem limite de profundidade fixo, com deadline de
/// seguranca de 10s. Chamada BLOQUEANTE (pode levar ate o deadline inteiro numa
/// arvore vazia grande) — Kotlin SEMPRE de `Dispatchers.IO`, nunca da UI thread.
/// Retorna `"{0|1}\t{0|1}"` (has_media\tcompleted_fully) ou `"ERROR:<CODE>:<mensagem>"`.
/// `cancel_token` (0 = none) lets `cancel_folder_scan` stop it between listings.
#[no_mangle]
pub extern "C" fn smb_scan_folder_has_media(
    host: *const std::os::raw::c_char,
    port: i32,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    domain: *const std::os::raw::c_char,
    share: *const std::os::raw::c_char,
    path: *const std::os::raw::c_char,
    cancel_token: u64,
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
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        let domain = cstr_to_string(domain).unwrap_or_default();
        protocols::smb::SmbTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            share,
            path: String::new(),
            username,
            password,
            domain,
        }
    };
    let path = unsafe { cstr_to_string(path).unwrap_or_default() };

    folder_scan_to_wire(cancel_token, |cancel| {
        protocols::smb::scan_has_media(&target, &path, cancel)
    })
}

/// T6.4: inicia playback de um arquivo via FTP. Mesma logica de
/// `start_smb_playback` (credenciais como parametros separados, nunca uma
/// URI unica cruzando o JNI) — ver esse comentario para a justificativa
/// completa, identica aqui.
#[no_mangle]
pub extern "C" fn start_ftp_playback(
    host: *const std::os::raw::c_char,
    port: i32,
    path: *const std::os::raw::c_char,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    start_time_sec: f32,
) {
    // Ver comentario em start_smb_playback.
    core::thumbnail::cancel_strip_generation();
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return,
        };
        let path = match cstr_to_string(path) {
            Some(s) => s,
            None => return,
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

    let seq = begin_player_command(PRIMARY_HANDLE, true);
    spawn_loading(move || {
        let internal_uri = target.to_internal();
        unsafe {
            log(
                4,
                &format!(
                    "Loading FTP video: {}",
                    protocols::ftp::redact(&internal_uri)
                ),
            );
        }

        if let Ok(mut controller) = CONTROLLER.lock() {
            if !is_latest_player_command(PRIMARY_INDEX, seq) {
                return;
            }
            reset_3d_mode();
            reset_quality_for_new_video();
            controller.stop();
            apply_playback_preferences_before_load(&mut controller);
            if let Err(e) = controller.load_at(&internal_uri, f64::from(start_time_sec)) {
                unsafe {
                    log(6, &format!("Error loading FTP video: {:?}", e));
                }
                set_last_playback_error(format!("{:?}", e));
                set_quality_content_fps(0.0);
                clear_network_source_after_failed_load(PRIMARY_HANDLE, seq);
            } else {
                apply_screen_mode_after_load(&controller);
                set_quality_content_fps(controller.video_fps());
                unsafe {
                    log(4, "FTP video loaded successfully!");
                }
            }
        }
    });
}

/// T6.1/T6.4: lista um diretorio num servidor FTP (tambem serve de "testar
/// conexao"). Chamada BLOQUEANTE, mesma ressalva de `smb_list_shares` —
/// Kotlin SEMPRE de `Dispatchers.IO`. Cada linha do retorno e
/// `nome\t{0|1}\ttamanho` (1 = diretorio), ou `"ERROR:<CODE>:<mensagem>"`.
#[no_mangle]
pub extern "C" fn ftp_list_directory(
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
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        protocols::ftp::FtpTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            path: String::new(),
            username,
            password,
        }
    };
    let path = unsafe { cstr_to_string(path).unwrap_or_default() };

    match protocols::ftp::list_directory(&target, &path) {
        Ok(entries) => {
            let lines: Vec<String> = entries
                .into_iter()
                .map(|e| {
                    format!(
                        "{}\t{}\t{}\t{}",
                        e.name,
                        if e.is_dir { 1 } else { 0 },
                        e.size,
                        e.mtime
                    )
                })
                .collect();
            string_to_c_char(lines.join("\n"))
        }
        Err(e) => error_to_c_char(e),
    }
}

/// Poda de pastas vazias (rede) — ver comentario de `smb_scan_folder_has_media`,
/// mesmo contrato de entrada/saida, aqui para `protocols::ftp::scan_has_media`.
#[no_mangle]
pub extern "C" fn ftp_scan_folder_has_media(
    host: *const std::os::raw::c_char,
    port: i32,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    path: *const std::os::raw::c_char,
    cancel_token: u64,
) -> *mut std::os::raw::c_char {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return error_to_c_char("host invalido"),
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        protocols::ftp::FtpTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            path: String::new(),
            username,
            password,
        }
    };
    let path = unsafe { cstr_to_string(path).unwrap_or_default() };

    folder_scan_to_wire(cancel_token, |cancel| {
        protocols::ftp::scan_has_media(&target, &path, cancel)
    })
}

/// T6.4: inicia playback de um arquivo via SFTP. Mesma logica de
/// `start_ftp_playback`/`start_smb_playback` (credenciais como parametros
/// separados). `private_key` e o CONTEUDO PEM (nao um caminho de arquivo —
/// ver `protocols::sftp::uri`), ponteiro nulo ou string vazia = autenticacao
/// por senha em vez de chave.
#[no_mangle]
pub extern "C" fn start_sftp_playback(
    host: *const std::os::raw::c_char,
    port: i32,
    path: *const std::os::raw::c_char,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    private_key: *const std::os::raw::c_char,
    expected_fingerprint: *const std::os::raw::c_char,
    start_time_sec: f32,
) {
    // Ver comentario em start_smb_playback.
    core::thumbnail::cancel_strip_generation();
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return,
        };
        let path = match cstr_to_string(path) {
            Some(s) => s,
            None => return,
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
    if let Err(e) = target.validate() {
        unsafe {
            log(6, &format!("Error loading SFTP video: {e}"));
        }
        set_last_playback_error(e);
        return;
    }

    let seq = begin_player_command(PRIMARY_HANDLE, true);
    spawn_loading(move || {
        let internal_uri = target.to_internal();
        unsafe {
            log(
                4,
                &format!(
                    "Loading SFTP video: {}",
                    protocols::sftp::redact(&internal_uri)
                ),
            );
        }

        if let Ok(mut controller) = CONTROLLER.lock() {
            if !is_latest_player_command(PRIMARY_INDEX, seq) {
                return;
            }
            reset_3d_mode();
            reset_quality_for_new_video();
            controller.stop();
            apply_playback_preferences_before_load(&mut controller);
            if let Err(e) = controller.load_at(&internal_uri, f64::from(start_time_sec)) {
                unsafe {
                    log(6, &format!("Error loading SFTP video: {:?}", e));
                }
                set_last_playback_error(format!("{:?}", e));
                set_quality_content_fps(0.0);
                clear_network_source_after_failed_load(PRIMARY_HANDLE, seq);
            } else {
                apply_screen_mode_after_load(&controller);
                set_quality_content_fps(controller.video_fps());
                unsafe {
                    log(4, "SFTP video loaded successfully!");
                }
            }
        }
    });
}

/// T6.2/T6.4: lista um diretorio num servidor SFTP (tambem serve de "testar
/// conexao"). Chamada BLOQUEANTE, mesma ressalva de `smb_list_shares`.
/// Mesmo formato de retorno de `ftp_list_directory`.
#[no_mangle]
pub extern "C" fn sftp_list_directory(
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
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        let private_key = cstr_to_string(private_key).filter(|s| !s.is_empty());
        let expected_fingerprint = cstr_to_string(expected_fingerprint).filter(|s| !s.is_empty());
        protocols::sftp::SftpTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            path: String::new(),
            username,
            password,
            private_key,
            expected_fingerprint,
        }
    };
    if let Err(e) = target.validate() {
        return error_to_c_char(e);
    }
    let path = unsafe { cstr_to_string(path).unwrap_or_default() };

    match protocols::sftp::list_directory(&target, &path) {
        Ok(entries) => {
            let lines: Vec<String> = entries
                .into_iter()
                .map(|e| {
                    format!(
                        "{}\t{}\t{}\t{}",
                        e.name,
                        if e.is_dir { 1 } else { 0 },
                        e.size,
                        e.mtime
                    )
                })
                .collect();
            string_to_c_char(lines.join("\n"))
        }
        Err(e) => error_to_c_char(e),
    }
}

/// Poda de pastas vazias (rede) — ver comentario de `smb_scan_folder_has_media`,
/// mesmo contrato de entrada/saida, aqui para `protocols::sftp::scan_has_media`.
#[no_mangle]
pub extern "C" fn sftp_scan_folder_has_media(
    host: *const std::os::raw::c_char,
    port: i32,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    private_key: *const std::os::raw::c_char,
    expected_fingerprint: *const std::os::raw::c_char,
    path: *const std::os::raw::c_char,
    cancel_token: u64,
) -> *mut std::os::raw::c_char {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return error_to_c_char("host invalido"),
        };
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        let private_key = cstr_to_string(private_key).filter(|s| !s.is_empty());
        let expected_fingerprint = cstr_to_string(expected_fingerprint).filter(|s| !s.is_empty());
        protocols::sftp::SftpTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            path: String::new(),
            username,
            password,
            private_key,
            expected_fingerprint,
        }
    };
    if let Err(e) = target.validate() {
        return error_to_c_char(e);
    }
    let path = unsafe { cstr_to_string(path).unwrap_or_default() };

    folder_scan_to_wire(cancel_token, |cancel| {
        protocols::sftp::scan_has_media(&target, &path, cancel)
    })
}

/// T6.2 / #57: Consulta o fingerprint SHA-256 da host key do servidor SFTP (TOFU) sem autenticar.
#[no_mangle]
pub extern "C" fn sftp_probe_host_key(
    host: *const std::os::raw::c_char,
    port: i32,
) -> *mut std::os::raw::c_char {
    let host = match unsafe { cstr_to_string(host) } {
        Some(s) => s,
        None => return error_to_c_char("host invalido"),
    };
    let port = port.clamp(1, u16::MAX as i32) as u16;
    match protocols::sftp::probe_host_key(&host, port) {
        Ok(fp) => string_to_c_char(fp),
        Err(e) => error_to_c_char(e),
    }
}

/// Drops the pooled SMB/SFTP/FTP/NFS sessions of a server (called when the user removes it).
/// Does not block: the sessions are closed in the background.
#[no_mangle]
pub extern "C" fn smb_close_pooled_sessions(host: *const std::os::raw::c_char, port: i32) {
    if let Some(host) = unsafe { cstr_to_string(host) } {
        protocols::smb::close_pooled_sessions(&host, port.clamp(1, u16::MAX as i32) as u16);
    }
}

#[no_mangle]
pub extern "C" fn sftp_close_pooled_sessions(host: *const std::os::raw::c_char, port: i32) {
    if let Some(host) = unsafe { cstr_to_string(host) } {
        protocols::sftp::close_pooled_sessions(&host, port.clamp(1, u16::MAX as i32) as u16);
    }
}

#[no_mangle]
pub extern "C" fn ftp_close_pooled_sessions(host: *const std::os::raw::c_char, port: i32) {
    if let Some(host) = unsafe { cstr_to_string(host) } {
        protocols::ftp::close_pooled_sessions(&host, port.clamp(1, u16::MAX as i32) as u16);
    }
}

#[no_mangle]
pub extern "C" fn nfs_close_pooled_sessions(host: *const std::os::raw::c_char, port: i32) {
    if let Some(host) = unsafe { cstr_to_string(host) } {
        protocols::nfs::close_pooled_sessions(&host, port.clamp(1, u16::MAX as i32) as u16);
    }
}

/// T5.1/T5.4: Inicia playback de vídeo a partir de um compartilhamento NFS.
#[no_mangle]
pub extern "C" fn start_nfs_playback(
    host: *const std::os::raw::c_char,
    port: i32,
    export_path: *const std::os::raw::c_char,
    file_path: *const std::os::raw::c_char,
    version: i32,
    start_time_sec: f32,
) {
    // Ver comentario em start_smb_playback.
    core::thumbnail::cancel_strip_generation();
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return,
        };
        let export_path = match cstr_to_string(export_path) {
            Some(s) => s,
            None => return,
        };
        let file_path = match cstr_to_string(file_path) {
            Some(s) => s,
            None => return,
        };
        protocols::nfs::NfsTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            export_path,
            file_path,
            version: version.clamp(3, 4) as u8,
        }
    };

    let seq = begin_player_command(PRIMARY_HANDLE, true);
    spawn_loading(move || {
        let internal_uri = target.to_internal();
        unsafe {
            log(
                4,
                &format!(
                    "Loading NFS video: {}",
                    protocols::nfs::redact(&internal_uri)
                ),
            );
        }

        if let Ok(mut controller) = CONTROLLER.lock() {
            if !is_latest_player_command(PRIMARY_INDEX, seq) {
                return;
            }
            reset_3d_mode();
            reset_quality_for_new_video();
            controller.stop();
            apply_playback_preferences_before_load(&mut controller);
            if let Err(e) = controller.load_at(&internal_uri, f64::from(start_time_sec)) {
                unsafe {
                    log(6, &format!("Error loading NFS video: {:?}", e));
                }
                set_last_playback_error(format!("{:?}", e));
                set_quality_content_fps(0.0);
                clear_network_source_after_failed_load(PRIMARY_HANDLE, seq);
            } else {
                apply_screen_mode_after_load(&controller);
                set_quality_content_fps(controller.video_fps());
                unsafe {
                    log(4, "NFS video loaded successfully!");
                }
            }
        }
    });
}

/// T5.2/T5.4: Lista arquivos e pastas num servidor NFS. Chamada BLOQUEANTE.
#[no_mangle]
pub extern "C" fn nfs_list_directory(
    host: *const std::os::raw::c_char,
    port: i32,
    export_path: *const std::os::raw::c_char,
    dir_path: *const std::os::raw::c_char,
    version: i32,
) -> *mut std::os::raw::c_char {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return error_to_c_char("host invalido"),
        };
        let export_path = match cstr_to_string(export_path) {
            Some(s) => s,
            None => return error_to_c_char("export_path invalido"),
        };
        protocols::nfs::NfsTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            export_path,
            file_path: String::new(),
            version: version.clamp(3, 4) as u8,
        }
    };
    let dir_path = unsafe { cstr_to_string(dir_path).unwrap_or_default() };

    match protocols::nfs::list_directory(&target, &dir_path) {
        Ok(entries) => {
            let lines: Vec<String> = entries
                .into_iter()
                .map(|e| {
                    format!(
                        "{}\t{}\t{}\t{}",
                        e.name,
                        if e.is_dir { 1 } else { 0 },
                        e.size,
                        e.mtime
                    )
                })
                .collect();
            string_to_c_char(lines.join("\n"))
        }
        Err(e) => error_to_c_char(e),
    }
}

/// Poda de pastas vazias (rede) — ver comentario de `smb_scan_folder_has_media`,
/// mesmo contrato de entrada/saida, aqui para `protocols::nfs::scan_has_media`.
#[no_mangle]
pub extern "C" fn nfs_scan_folder_has_media(
    host: *const std::os::raw::c_char,
    port: i32,
    export_path: *const std::os::raw::c_char,
    dir_path: *const std::os::raw::c_char,
    version: i32,
    cancel_token: u64,
) -> *mut std::os::raw::c_char {
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return error_to_c_char("host invalido"),
        };
        let export_path = match cstr_to_string(export_path) {
            Some(s) => s,
            None => return error_to_c_char("export_path invalido"),
        };
        protocols::nfs::NfsTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            export_path,
            file_path: String::new(),
            version: version.clamp(3, 4) as u8,
        }
    };
    let dir_path = unsafe { cstr_to_string(dir_path).unwrap_or_default() };

    folder_scan_to_wire(cancel_token, |cancel| {
        protocols::nfs::scan_has_media(&target, &dir_path, cancel)
    })
}

/// T5.2/T5.4: Lista exports disponíveis num servidor NFS. Chamada BLOQUEANTE.
#[no_mangle]
pub extern "C" fn nfs_list_exports(
    host: *const std::os::raw::c_char,
    port: i32,
) -> *mut std::os::raw::c_char {
    let host = match unsafe { cstr_to_string(host) } {
        Some(s) => s,
        None => return error_to_c_char("host invalido"),
    };
    let port = port.clamp(1, u16::MAX as i32) as u16;

    match protocols::nfs::list_exports(&host, port) {
        Ok(exports) => string_to_c_char(exports.join("\n")),
        Err(e) => error_to_c_char(e),
    }
}

/// T3.1/T3.2: Inicia playback de vídeo a partir de um servidor WebDAV.
#[no_mangle]
pub extern "C" fn start_webdav_playback(
    host: *const std::os::raw::c_char,
    port: i32,
    base_path: *const std::os::raw::c_char,
    file_path: *const std::os::raw::c_char,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    use_https: i32,
    accept_invalid_certs: i32,
    start_time_sec: f32,
) {
    // Ver comentario em start_smb_playback.
    core::thumbnail::cancel_strip_generation();
    let target = unsafe {
        let host = match cstr_to_string(host) {
            Some(s) => s,
            None => return,
        };
        let base_path = match cstr_to_string(base_path) {
            Some(s) => s,
            None => return,
        };
        let file_path = match cstr_to_string(file_path) {
            Some(s) => s,
            None => return,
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

    let seq = begin_player_command(PRIMARY_HANDLE, true);
    spawn_loading(move || {
        let internal_uri = target.to_internal();
        unsafe {
            log(
                4,
                &format!(
                    "Loading WebDAV video: {}",
                    protocols::webdav::redact(&internal_uri)
                ),
            );
        }

        if let Ok(mut controller) = CONTROLLER.lock() {
            if !is_latest_player_command(PRIMARY_INDEX, seq) {
                return;
            }
            reset_3d_mode();
            reset_quality_for_new_video();
            controller.stop();
            apply_playback_preferences_before_load(&mut controller);
            if let Err(e) = controller.load_at(&internal_uri, f64::from(start_time_sec)) {
                unsafe {
                    log(6, &format!("Error loading WebDAV video: {:?}", e));
                }
                set_last_playback_error(format!("{:?}", e));
                set_quality_content_fps(0.0);
                clear_network_source_after_failed_load(PRIMARY_HANDLE, seq);
            } else {
                apply_screen_mode_after_load(&controller);
                set_quality_content_fps(controller.video_fps());
                unsafe {
                    log(4, "WebDAV video loaded successfully!");
                }
            }
        }
    });
}

/// T3.1: Lista arquivos e pastas num servidor WebDAV via PROPFIND Depth: 1. Chamada BLOQUEANTE.
#[no_mangle]
pub extern "C" fn webdav_list_directory(
    host: *const std::os::raw::c_char,
    port: i32,
    base_path: *const std::os::raw::c_char,
    dir_path: *const std::os::raw::c_char,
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
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        protocols::webdav::WebdavTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            base_path,
            file_path: String::new(),
            username,
            password,
            use_https: use_https != 0,
            accept_invalid_certs: accept_invalid_certs != 0,
        }
    };
    let dir_path = unsafe { cstr_to_string(dir_path).unwrap_or_default() };

    match protocols::webdav::list_directory(&target, &dir_path) {
        Ok(entries) => {
            let lines: Vec<String> = entries
                .into_iter()
                .map(|e| {
                    format!(
                        "{}\t{}\t{}\t{}",
                        e.name,
                        if e.is_dir { 1 } else { 0 },
                        e.size,
                        e.mtime
                    )
                })
                .collect();
            string_to_c_char(lines.join("\n"))
        }
        Err(e) => error_to_c_char(e),
    }
}

/// Poda de pastas vazias (rede) — ver comentario de `smb_scan_folder_has_media`,
/// mesmo contrato de entrada/saida, aqui para `protocols::webdav::scan_has_media`.
#[no_mangle]
pub extern "C" fn webdav_scan_folder_has_media(
    host: *const std::os::raw::c_char,
    port: i32,
    base_path: *const std::os::raw::c_char,
    dir_path: *const std::os::raw::c_char,
    username: *const std::os::raw::c_char,
    password: *const std::os::raw::c_char,
    use_https: i32,
    accept_invalid_certs: i32,
    cancel_token: u64,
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
        let username = cstr_to_string(username).unwrap_or_default();
        let password = cstr_to_string(password).unwrap_or_default();
        protocols::webdav::WebdavTarget {
            host,
            port: port.clamp(1, u16::MAX as i32) as u16,
            base_path,
            file_path: String::new(),
            username,
            password,
            use_https: use_https != 0,
            accept_invalid_certs: accept_invalid_certs != 0,
        }
    };
    let dir_path = unsafe { cstr_to_string(dir_path).unwrap_or_default() };

    folder_scan_to_wire(cancel_token, |cancel| {
        protocols::webdav::scan_has_media(&target, &dir_path, cancel)
    })
}

/// T10.1: Varredura de servidores na rede local (mDNS + SSDP). Chamada BLOQUEANTE.
/// Retorna linhas separadas por '\n': "PROTOCOL\tNAME\tHOST\tPORT\tPATH"
#[no_mangle]
pub extern "C" fn discovery_scan_network(timeout_ms: u32) -> *mut std::os::raw::c_char {
    let servers = protocols::discovery::scan_local_network(timeout_ms as u64);
    let lines: Vec<String> = servers
        .into_iter()
        .map(|s| {
            format!(
                "{}\t{}\t{}\t{}\t{}",
                s.protocol, s.name, s.host, s.port, s.path
            )
        })
        .collect();
    string_to_c_char(lines.join("\n"))
}

/// T7.2: Obtém o Device Description XML de um servidor DLNA e retorna detalhes (friendlyName, controlURL, icon).
/// Chamada BLOQUEANTE. Retorna "OK\t{friendlyName}\t{controlURL}\t{iconUrl}" ou "ERROR:<CODE>:<msg>".
#[no_mangle]
pub extern "C" fn dlna_get_device_description(
    location: *const std::os::raw::c_char,
) -> *mut std::os::raw::c_char {
    let location_str = match unsafe { cstr_to_string(location) } {
        Some(s) => s,
        None => return error_to_c_char("location invalida"),
    };

    match protocols::dlna::fetch_device_description(&location_str) {
        Ok(dev) => string_to_c_char(format!(
            "OK\t{}\t{}\t{}",
            dev.friendly_name,
            dev.control_url,
            dev.icon_url.unwrap_or_default()
        )),
        Err(e) => error_to_c_char(e),
    }
}

/// T7.3: Lista o conteúdo de um container DLNA via SOAP Browse.
/// Chamada BLOQUEANTE. Retorna linhas separadas por '\n':
/// "id\ttitle\t{is_container 0|1}\turl\tsize\tduration_sec\tresolution\tthumbnail_url"
#[no_mangle]
pub extern "C" fn dlna_browse_directory(
    control_url: *const std::os::raw::c_char,
    object_id: *const std::os::raw::c_char,
    start_index: u32,
    max_count: u32,
) -> *mut std::os::raw::c_char {
    let control_url = match unsafe { cstr_to_string(control_url) } {
        Some(s) => s,
        None => return error_to_c_char("control_url invalida"),
    };
    let object_id = unsafe { cstr_to_string(object_id).unwrap_or_else(|| "0".to_string()) };

    match protocols::dlna::browse_directory(&control_url, &object_id, start_index, max_count) {
        Ok(items) => {
            let lines: Vec<String> = items
                .into_iter()
                .map(|item| {
                    format!(
                        "{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}",
                        item.id,
                        item.title,
                        if item.is_container { 1 } else { 0 },
                        item.res_url.unwrap_or_default(),
                        item.size_bytes.map(|s| s as i64).unwrap_or(-1),
                        item.duration_sec
                            .map(|d| format!("{:.2}", d))
                            .unwrap_or_default(),
                        item.resolution.unwrap_or_default(),
                        item.album_art_url.unwrap_or_default()
                    )
                })
                .collect();
            string_to_c_char(lines.join("\n"))
        }
        Err(e) => error_to_c_char(e),
    }
}

/// T8.1/T8.6: Faz o probe de variantes de uma URL M3U8 Master Playlist.
/// Chamada BLOQUEANTE. Retorna linhas separadas por '\n': "index\tbandwidth\twidthxheight\tcodecs\turl"
#[no_mangle]
pub extern "C" fn hls_probe_variants(
    url: *const std::os::raw::c_char,
) -> *mut std::os::raw::c_char {
    let url_str = match unsafe { cstr_to_string(url) } {
        Some(s) => s,
        None => return error_to_c_char("URL invalida"),
    };

    match protocols::hls::fetch_and_probe_variants(&url_str) {
        Ok(variants) => {
            let lines: Vec<String> = variants
                .into_iter()
                .enumerate()
                .map(|(idx, v)| {
                    let res_str = v
                        .resolution
                        .map(|(w, h)| format!("{w}x{h}"))
                        .unwrap_or_else(|| "auto".to_string());
                    format!(
                        "{}\t{}\t{}\t{}\t{}",
                        idx,
                        v.bandwidth,
                        res_str,
                        v.codecs.unwrap_or_default(),
                        v.url
                    )
                })
                .collect();
            string_to_c_char(lines.join("\n"))
        }
        Err(e) => error_to_c_char(e),
    }
}

/// T2.1/T2.6: Faz o probe de representações de uma URL MPD (MPEG-DASH).
/// Chamada BLOQUEANTE. Retorna linhas separadas por '\n': "index\tbandwidth\twidthxheight\tcodecs\tid"
#[no_mangle]
pub extern "C" fn dash_probe_representations(
    url: *const std::os::raw::c_char,
) -> *mut std::os::raw::c_char {
    let url_str = match unsafe { cstr_to_string(url) } {
        Some(s) => s,
        None => return error_to_c_char("URL invalida"),
    };

    match protocols::dash::fetch_and_probe_representations(&url_str) {
        Ok(reps) => {
            let lines: Vec<String> = reps
                .into_iter()
                .enumerate()
                .map(|(idx, r)| {
                    let res_str = match (r.width, r.height) {
                        (Some(w), Some(h)) => format!("{w}x{h}"),
                        _ => "auto".to_string(),
                    };
                    format!(
                        "{}\t{}\t{}\t{}\t{}",
                        idx,
                        r.bandwidth,
                        res_str,
                        r.codecs.unwrap_or_default(),
                        r.id
                    )
                })
                .collect();
            string_to_c_char(lines.join("\n"))
        }
        Err(e) => error_to_c_char(e),
    }
}

/// T7.1: probe HEAD-based de uma URL HTTP(S) — descobre ANTES de tocar se o
/// servidor suporta range requests (necessario pra seek) e o tamanho do
/// arquivo, para a UI poder avisar o usuario (doc, secao 7, aviso
/// explicito). Chamada BLOQUEANTE (rede sincrona) — chamar de
/// `Dispatchers.IO`. Retorno: `"OK\t{seekable 0|1}\t{content_length ou -1}"`
/// ou `"ERROR:<CODE>:<mensagem>"`.
#[no_mangle]
pub extern "C" fn probe_http_url(url: *const std::os::raw::c_char) -> *mut std::os::raw::c_char {
    let url = match unsafe { cstr_to_string(url) } {
        Some(s) => s,
        None => return error_to_c_char("URL invalida"),
    };
    let caps = protocols::http::probe(&url);
    if !caps.reachable {
        return error_to_c_char(
            caps.error
                .unwrap_or_else(|| format!("HTTP {}", caps.status)),
        );
    }
    string_to_c_char(format!(
        "OK\t{}\t{}",
        if caps.seekable { 1 } else { 0 },
        caps.content_length.map(|v| v as i64).unwrap_or(-1)
    ))
}

// ---------------------------------------------------------------------------
// Network connection timeout configuration
// ---------------------------------------------------------------------------

/// Configures the global network connection/request timeout in seconds.
#[no_mangle]
pub extern "C" fn set_network_connect_timeout_secs(secs: u32) {
    protocols::set_connect_timeout_secs(secs as u64);
}

/// Returns the configured global network connection/request timeout in seconds.
#[no_mangle]
pub extern "C" fn get_network_connect_timeout_secs() -> u32 {
    protocols::get_connect_timeout_secs() as u32
}
