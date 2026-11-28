//! Cliente NFS v3 puro-Rust (T5.1 / T5.2) para navegacao e streaming de rede.

pub mod client;
pub mod rpc;
pub mod source;
pub mod uri;

use crate::folder_scan::{FolderWalk, ScanResult, WalkEntry};
use client::list_exports as list_exports_on_server;
pub use client::{NfsClient, NfsDirEntry};
use media_logic::session::InterruptHandle;
pub use source::NfsFileSource;
pub use uri::{NfsTarget, is_nfs_uri, redact};

/// Lista os arquivos e pastas dentro de um diretorio NFS
pub fn list_directory(target: &NfsTarget, dir_path: &str) -> Result<Vec<NfsDirEntry>, String> {
    let (mut client, root_handle) = NfsClient::open_export(
        &target.host,
        target.port,
        &target.export_path,
        crate::connect_timeout(),
    )?;
    let (target_handle, _, is_dir) = client.resolve_path(&root_handle, dir_path)?;

    if !is_dir {
        return Err(format!("'{dir_path}' nao e um diretorio no export NFS"));
    }

    client.readdir(&target_handle)
}

/// Lista os exports disponiveis no servidor NFS
pub fn list_exports(host: &str, port: u16) -> Result<Vec<String>, String> {
    list_exports_on_server(host, port, crate::connect_timeout())
}

/// Breadth-first walk "does this folder hold any playable media?" (see `crate::folder_scan`).
/// Connects and mounts the export once, not once per level.
pub fn scan_has_media(
    target: &NfsTarget,
    dir_path: &str,
    cancel: InterruptHandle,
) -> Result<ScanResult, String> {
    if cancel.is_stopped() {
        return Ok(ScanResult::timed_out_assume_has_media());
    }
    let (mut client, root_handle) = NfsClient::open_export(
        &target.host,
        target.port,
        &target.export_path,
        crate::connect_timeout(),
    )?;
    Ok(
        FolderWalk::new(dir_path.to_string(), cancel).run_blocking(|current: &String| {
            let (handle, _, is_dir) = client.resolve_path(&root_handle, current)?;
            if !is_dir {
                return Ok(Vec::new());
            }
            let entries = client.readdir(&handle)?;
            Ok::<_, String>(
                entries
                    .into_iter()
                    .map(|e| {
                        if e.is_dir {
                            WalkEntry::Dir(if current.is_empty() {
                                e.name
                            } else {
                                format!("{}/{}", current, e.name)
                            })
                        } else if crate::folder_scan::is_media_filename(&e.name) {
                            WalkEntry::Media
                        } else {
                            WalkEntry::Other
                        }
                    })
                    .collect(),
            )
        }),
    )
}
