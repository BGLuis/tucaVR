//! Fonte de dados para streaming NFS implementando `RangeSource` para o `PrefetchReader`.

use super::client::{FileHandle, NfsClient};
use super::uri::NfsTarget;
use crate::prefetch::RangeSource;
use std::io;

pub struct NfsFileSource {
    target: NfsTarget,
    /// `None` only once `Drop` handed a pooled client back.
    client: Option<NfsClient>,
    file_handle: Vec<u8>,
    file_size: u64,
    /// Bytes por RPC READ, conforme o FSINFO do servidor.
    read_size: usize,
    /// Set by `open_for_probe`: the pooled mount `client` came from, handed back on drop unless
    /// a read failed (`reconnect` then replaced the client).
    pooled: Option<NfsPooled>,
}

struct NfsPooled {
    root: FileHandle,
    epoch: u64,
}

impl NfsFileSource {
    /// Like `open`, on a mount from the pool shared with listings and folder scans, so a
    /// thumbnail probe skips the rpcbind query, the MOUNT and two TCP connects.
    pub fn open_for_probe(target: &NfsTarget) -> Result<Self, String> {
        let mut session = super::checkout_or_mount(target)?;
        let (file_handle, file_size, is_dir) = match session
            .client
            .resolve_path(&session.root, &target.file_path)
        {
            Ok(resolved) => resolved,
            Err(e) => {
                super::checkin(target, session);
                return Err(e);
            }
        };
        if is_dir {
            super::checkin(target, session);
            return Err(format!(
                "'{}' e um diretorio, nao um arquivo de midia",
                target.file_path
            ));
        }
        let read_size = session.client.read_size(&session.root);
        let super::NfsSession {
            client,
            root,
            epoch,
        } = session;
        Ok(Self {
            target: target.clone(),
            client: Some(client),
            file_handle,
            file_size,
            read_size,
            pooled: Some(NfsPooled { root, epoch }),
        })
    }

    pub fn open(target: &NfsTarget) -> Result<Self, String> {
        let (mut client, root_handle) = NfsClient::open_export(
            &target.host,
            target.port,
            &target.export_path,
            crate::connect_timeout(),
        )?;
        let (file_handle, file_size, is_dir) =
            client.resolve_path(&root_handle, &target.file_path)?;

        if is_dir {
            return Err(format!(
                "'{}' e um diretorio, nao um arquivo de midia",
                target.file_path
            ));
        }

        let read_size = client.read_size(&root_handle);

        Ok(Self {
            target: target.clone(),
            client: Some(client),
            file_handle,
            file_size,
            read_size,
            pooled: None,
        })
    }

    fn reconnect(&mut self) -> Result<(), String> {
        self.pooled = None;
        let (mut client, root_handle) = NfsClient::open_export(
            &self.target.host,
            self.target.port,
            &self.target.export_path,
            crate::connect_timeout(),
        )?;
        let (file_handle, file_size, _) =
            client.resolve_path(&root_handle, &self.target.file_path)?;
        self.read_size = client.read_size(&root_handle);
        self.client = Some(client);
        self.file_handle = file_handle;
        self.file_size = file_size;
        Ok(())
    }
}

impl RangeSource for NfsFileSource {
    fn read_range(&mut self, offset: u64, buf: &mut [u8]) -> io::Result<usize> {
        if offset >= self.file_size || buf.is_empty() {
            return Ok(0);
        }

        let max_to_read = (self.file_size - offset).min(buf.len() as u64) as usize;
        let mut total_read = 0;

        while total_read < max_to_read {
            let cur_offset = offset + (total_read as u64);
            let chunk_size = (max_to_read - total_read).min(self.read_size) as u32;

            let read_res = self
                .client
                .as_mut()
                .ok_or_else(|| io::Error::other("NfsFileSource ja fechado"))?
                .read(&self.file_handle, cur_offset, chunk_size);
            let (data, eof) = match read_res {
                Ok(res) => res,
                Err(err_msg) => {
                    // Tenta reconectar 1 vez em caso de timeout/queda
                    if let Ok(()) = self.reconnect() {
                        self.client
                            .as_mut()
                            .ok_or_else(|| io::Error::other("NfsFileSource ja fechado"))?
                            .read(&self.file_handle, cur_offset, chunk_size)
                            .map_err(|e| io::Error::new(io::ErrorKind::ConnectionReset, e))?
                    } else {
                        return Err(io::Error::new(io::ErrorKind::ConnectionReset, err_msg));
                    }
                }
            };

            if data.is_empty() {
                break;
            }

            buf[total_read..total_read + data.len()].copy_from_slice(&data);
            total_read += data.len();

            if eof {
                break;
            }
        }

        Ok(total_read)
    }

    fn len(&self) -> Option<u64> {
        Some(self.file_size)
    }
}

impl Drop for NfsFileSource {
    fn drop(&mut self) {
        // NFSv3 is stateless: there is no open file to close, the connection is reusable as is.
        if let (Some(NfsPooled { root, epoch }), Some(client)) =
            (self.pooled.take(), self.client.take())
        {
            super::checkin(&self.target, super::NfsSession::new(client, root, epoch));
        }
    }
}
