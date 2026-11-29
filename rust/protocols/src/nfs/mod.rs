//! Cliente NFS v3 puro-Rust (T5.1 / T5.2) para navegacao e streaming de rede.

pub mod client;
pub mod rpc;
pub mod source;
pub mod uri;

use crate::folder_scan::{FolderWalk, ScanResult, WalkEntry};
use crate::session_pool::{MAX_IDLE_PER_KEY, PoolKey, SESSION_TTL, SessionPool};
use client::list_exports as list_exports_on_server;
pub use client::{FileHandle, NfsClient, NfsDirEntry};
use media_logic::session::InterruptHandle;
pub use source::NfsFileSource;
use std::sync::LazyLock;
pub use uri::{NfsTarget, is_nfs_uri, redact};

/// A mounted export: the NFS connection plus the export's root handle.
pub(crate) struct NfsSession {
    pub(crate) client: NfsClient,
    pub(crate) root: FileHandle,
    epoch: u64,
}

impl NfsSession {
    pub(crate) fn new(client: NfsClient, root: FileHandle, epoch: u64) -> Self {
        Self {
            client,
            root,
            epoch,
        }
    }
}

static NFS_POOL: LazyLock<SessionPool<NfsSession>> =
    LazyLock::new(|| SessionPool::new(SESSION_TTL, MAX_IDLE_PER_KEY));

fn pool_key(target: &NfsTarget) -> PoolKey {
    PoolKey::new(&target.host, target.port, &[&target.export_path])
}

/// A pooled mount that still answers the NULL procedure, or a new one. Reuse skips the rpcbind
/// query, the MOUNT and the two TCP connects; a connection the server dropped while idle (restart)
/// fails the ping and is closed instead of failing the caller.
pub(crate) fn checkout_or_mount(target: &NfsTarget) -> Result<NfsSession, String> {
    loop {
        let (session, _expired) = NFS_POOL.checkout(&pool_key(target));
        let Some(mut session) = session else { break };
        if session.client.ping() {
            return Ok(session);
        }
    }
    let epoch = NFS_POOL.epoch(&target.host, target.port);
    let (client, root) = NfsClient::open_export(
        &target.host,
        target.port,
        &target.export_path,
        crate::connect_timeout(),
    )?;
    Ok(NfsSession::new(client, root, epoch))
}

pub(crate) fn checkin(target: &NfsTarget, session: NfsSession) {
    let epoch = session.epoch;
    drop(NFS_POOL.checkin(pool_key(target), session, epoch));
}

/// Drops every pooled mount of a server (called when the user deletes it). NFSv3 keeps no
/// server-side state to release: dropping closes the TCP connection.
pub fn close_pooled_sessions(host: &str, port: u16) {
    drop(NFS_POOL.drain_server(host, port));
}

/// Lista os arquivos e pastas dentro de um diretorio NFS
pub fn list_directory(target: &NfsTarget, dir_path: &str) -> Result<Vec<NfsDirEntry>, String> {
    let mut session = checkout_or_mount(target)?;
    let (target_handle, _, is_dir) = session.client.resolve_path(&session.root, dir_path)?;

    if !is_dir {
        checkin(target, session);
        return Err(format!("'{dir_path}' nao e um diretorio no export NFS"));
    }

    let entries = session.client.readdir(&target_handle)?;
    checkin(target, session);
    Ok(entries)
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
    let mut session = checkout_or_mount(target)?;
    let result = scan_on(&mut session.client, &session.root, dir_path, cancel);
    // A scan that did not finish may have stopped on a listing error: do not pool that session.
    if result.completed_fully {
        checkin(target, session);
    }
    Ok(result)
}

/// A folder the walk still has to list: its path, and its handle when READDIRPLUS gave one.
type PendingDir = (String, Option<client::FileHandle>);

/// `scan_has_media` on an open client. Children are listed through the handle READDIRPLUS
/// returned with them; only the start folder, and a child the server sent without a handle,
/// are resolved from the export root.
pub fn scan_on(
    client: &mut NfsClient,
    root_handle: &[u8],
    dir_path: &str,
    cancel: InterruptHandle,
) -> ScanResult {
    let start: PendingDir = (dir_path.to_string(), None);
    FolderWalk::new(start, cancel).run_blocking(|(current, known_handle): &PendingDir| {
        let handle = match known_handle {
            Some(handle) => handle.clone(),
            None => {
                let (handle, _, is_dir) = client.resolve_path(root_handle, current)?;
                if !is_dir {
                    return Ok(Vec::new());
                }
                handle
            }
        };
        let entries = client.readdir_with_handles(&handle)?;
        Ok::<_, String>(
            entries
                .into_iter()
                .map(|(e, child_handle)| {
                    if e.is_dir {
                        let path = if current.is_empty() {
                            e.name
                        } else {
                            format!("{}/{}", current, e.name)
                        };
                        WalkEntry::Dir((path, child_handle))
                    } else if crate::folder_scan::is_media_filename(&e.name) {
                        WalkEntry::Media
                    } else {
                        WalkEntry::Other
                    }
                })
                .collect(),
        )
    })
}
