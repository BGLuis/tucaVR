//! Cliente FTP (T6.1) construido sobre a crate `suppaftp` (pura Rust, API
//! bloqueante nativa) — diferente de SMB e SFTP, aqui NAO ha ponte
//! async->sync via `tokio::block_on` (ver `crate::smb`): a API de
//! `suppaftp::FtpStream` ja e sincrona de fabrica, o que casa diretamente
//! com o que o FFmpeg custom I/O exige (callbacks sincronos rodando na
//! thread que os chama — ver `crate::prefetch`).
//!
//! **Modo passivo e obrigatorio** (doc, secao 6, aviso "FTP modo passivo"):
//! o Quest 3 fica atras de NAT/firewall do roteador Wi-Fi, e o modo ativo
//! FTP (servidor conecta de volta ao cliente) simplesmente nao chega la.
//! `ImplFtpStream` ja nasce em `Mode::Passive` por padrao, mas fixamos isso
//! explicitamente com `set_mode` em vez de confiar no default da crate — se
//! uma versao futura da `suppaftp` mudar o default, nao queremos regressar
//! silenciosamente para ativo.
//!
//! **Seek via REST+RETR e o ponto mais delicado deste modulo** (doc, secao
//! 6, aviso "FTP seek e problematico"): o protocolo FTP nao tem um
//! primitivo de leitura posicional — so da pra pedir "envie o arquivo a
//! partir do byte X" (`REST X` + `RETR`), o que abre uma NOVA conexao de
//! dados. Isso e caro se feito a cada `read_range`. Mas o `PrefetchReader`
//! (`crate::prefetch`) que envolve `FtpFileSource` chama `read_range` com
//! offsets crescentes e contiguos durante playback sequencial normal — so
//! "pula" (offset descontinuo) quando o demuxer faz um seek de verdade
//! (cues no fim de um MKV, por exemplo). Entao `FtpFileSource` mantem UM
//! stream de dados aberto e sua posicao atual: se o offset pedido bate com
//! a posicao atual, so continua lendo do stream ja aberto (barato); so
//! reconecta (REST+RETR) quando o offset realmente muda. Reconectar a cada
//! chamada, ignorando esse fast-path, anularia todo o ganho de
//! batching de 4MB que o `PrefetchReader` foi desenhado pra dar (ver
//! `crate::prefetch`, topo do arquivo).
//!
//! **O que NAO esta implementado** (fora do escopo desta sessao, honesto em
//! vez de fingido, mesmo padrao de `crate::smb`): FTPS/TLS (a crate esta
//! configurada sem a feature de TLS — FTP em si e sempre texto claro, doc
//! secao 6 aviso "FTP senha em texto claro"; recomendacao la e usar SFTP
//! quando possivel), keepalive em cima de idle timeout do servidor (doc,
//! secao 6, nota "Timeout agressivo" — a `suppaftp` nao tem um equivalente
//! ao `ClientConfig::auto_reconnect` da `smb2`). `FtpFileSource::read_range`
//! reconecta a conexao de controle e tenta a mesma leitura mais uma vez se um
//! erro de I/O acontecer (mesmo padrao de `SftpFileSource`, ver
//! `crate::sftp`), mas nao ha keepalive proativo antes de um erro ocorrer.

pub mod uri;

pub use uri::{FtpTarget, is_ftp_uri, redact};

use crate::folder_scan::{FolderWalk, ScanResult, WalkEntry};
use crate::prefetch::RangeSource;
use crate::session_pool::{MAX_IDLE_PER_KEY, PoolKey, SESSION_TTL, SessionPool};
use media_logic::session::InterruptHandle;
use std::io::{self, Read};
use std::net::ToSocketAddrs;
use std::sync::LazyLock;
use std::time::Duration;
use suppaftp::list::{File as FtpListFile, ListParser};
use suppaftp::types::{FileType, FtpError};
use suppaftp::{FtpStream, Mode, Status};

/// Paridade com `SFTP_CHUNK_RETRY_ATTEMPTS`/`SMB_CHUNK_RETRY_ATTEMPTS`/
/// `HTTP_CHUNK_RETRY_ATTEMPTS` (ver `crate::sftp`/`crate::smb`/`crate::http`) —
/// mas aqui vira "retry da leitura inteira apos reconectar", nao "retry de um
/// sub-chunk": FTP não tem sub-leituras concorrentes, é um único stream RETR
/// sequencial (ver comentário no topo do arquivo), então não há chunks
/// paralelos pra retentar individualmente. Antes disto, `read_range` so
/// tentava reconectar e reler UMA vez, sem nenhum backoff entre as duas
/// tentativas; agora usa o mesmo orçamento/jitter dos outros três protocolos.
const FTP_CHUNK_RETRY_ATTEMPTS: u32 = 2;
const FTP_CHUNK_RETRY_BACKOFF_BASE: Duration = Duration::from_millis(200);
const FTP_CHUNK_RETRY_BACKOFF_CAP: Duration = Duration::from_secs(2);

/// Login anonimo (T6.1 "login... + anonymous"): convencao padrao do
/// protocolo (RFC 1635) e usar o usuario literal `anonymous` com uma senha
/// "email-like" qualquer — muitos servidores nem validam o valor da senha,
/// so exigem que o campo nao esteja vazio.
const ANONYMOUS_USER: &str = "anonymous";
const ANONYMOUS_PASSWORD: &str = "anonymous@vrplayer.local";

fn resolve(host: &str, port: u16) -> io::Result<std::net::SocketAddr> {
    (host, port).to_socket_addrs()?.next().ok_or_else(|| {
        io::Error::new(
            io::ErrorKind::NotFound,
            format!("nao foi possivel resolver {host}:{port}"),
        )
    })
}

/// Conecta, autentica (usuario/senha OU anonimo se `username` vazio) e forca
/// modo passivo. Usado tanto por `list_directory` (conexao curta) quanto por
/// `FtpFileSource::open` (conexao de vida longa pelo tempo do playback).
fn connect_and_login(t: &FtpTarget) -> Result<FtpStream, String> {
    let addr = resolve(&t.host, t.port).map_err(|e| e.to_string())?;
    let mut stream =
        FtpStream::connect_timeout(addr, crate::connect_timeout()).map_err(|e| e.to_string())?;
    // T6.1: modo passivo obrigatorio — ver comentario no topo do arquivo.
    stream.set_mode(Mode::Passive);
    if t.username.is_empty() {
        stream.login(ANONYMOUS_USER, ANONYMOUS_PASSWORD)
    } else {
        stream.login(t.username.as_str(), t.password.as_str())
    }
    .map_err(|e| e.to_string())?;
    // TYPE I (binario) — sem isso alguns servidores fazem traducao de fim de
    // linha em modo ASCII (default do FTP), o que corromperia qualquer
    // arquivo de video. Tambem deixa SIZE/REST consistentes com o que RETR
    // de fato transfere.
    stream
        .transfer_type(FileType::Binary)
        .map_err(|e| e.to_string())?;
    Ok(stream)
}

pub struct FtpDirEntry {
    pub name: String,
    pub is_dir: bool,
    pub size: u64,
    pub mtime: i64,
}

fn from_list_file(f: FtpListFile) -> FtpDirEntry {
    let mtime = f
        .modified()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_secs() as i64)
        .unwrap_or(0);
    FtpDirEntry {
        name: f.name().to_string(),
        is_dir: f.is_directory(),
        size: f.size() as u64,
        mtime,
    }
}

/// Lista um diretorio no servidor (T6.1 "listar diretorios"). `path` vazio =
/// diretorio corrente (home do usuario logo apos o login).
///
/// Prefere `MLSD` (formato maquina-legivel, RFC 3659 — parsing determinístico
/// via `type=`/`size=` em vez de heuristica sobre a saida de `ls -l`), mas
/// nem todo servidor o implementa (por exemplo o `vsftpd` usado no ambiente
/// de teste deste crate, `docker/network-tests`, responde `500 Unknown
/// command` pra MLSD) — nesse caso cai pra `LIST` e usa o parser
/// POSIX/DOS que a propria `suppaftp` ja tem (`suppaftp::list::File::from_str`).
pub fn list_directory(t: &FtpTarget, path: &str) -> Result<Vec<FtpDirEntry>, String> {
    let mut session = checkout_or_connect(t)?;
    let entries = session.list(path)?;
    checkin(t, session);
    Ok(entries)
}

static FTP_POOL: LazyLock<SessionPool<FtpSession>> =
    LazyLock::new(|| SessionPool::new(SESSION_TTL, MAX_IDLE_PER_KEY));

fn pool_key(t: &FtpTarget) -> PoolKey {
    PoolKey::new(&t.host, t.port, &[&t.username, &t.password])
}

/// An idle session that still answers `NOOP`. One round trip, against the TCP connect, banner,
/// `USER`/`PASS` and `TYPE I` of a new one; a session the server dropped while idle (timeout,
/// restart) fails it and is closed instead of failing the caller.
fn checkout_live(t: &FtpTarget) -> Option<FtpSession> {
    loop {
        // Expired sessions are only dropped: QUIT to a dead server would wait for its timeout.
        let (session, _expired) = FTP_POOL.checkout(&pool_key(t));
        let mut session = session?;
        if session.stream.noop().is_ok() {
            return Some(session);
        }
    }
}

fn checkout_or_connect(t: &FtpTarget) -> Result<FtpSession, String> {
    match checkout_live(t) {
        Some(session) => Ok(session),
        None => FtpSession::connect(t),
    }
}

fn checkin(t: &FtpTarget, session: FtpSession) {
    let epoch = session.epoch;
    drop(FTP_POOL.checkin(pool_key(t), session, epoch));
}

/// Drops every pooled session of a server (called when the user deletes it). Dropping closes
/// the control connection without a QUIT, so a dead server never stalls the caller.
pub fn close_pooled_sessions(host: &str, port: u16) {
    drop(FTP_POOL.drain_server(host, port));
}

/// The server answered "unknown command" / "not implemented": no other folder will get a different
/// answer on this server, unlike a 550 for one unreadable folder.
fn is_unsupported_command(err: &FtpError) -> bool {
    matches!(
        err,
        FtpError::UnexpectedResponse(response) if matches!(
            response.status,
            Status::BadCommand
                | Status::NotImplemented
                | Status::NotImplementedParameter
                | Status::CommandNotImplemented
        )
    )
}

/// A logged-in control connection plus what it learned about the server.
pub struct FtpSession {
    stream: FtpStream,
    mlsd_unsupported: bool,
    mlsd_attempts: u32,
    epoch: u64,
}

impl FtpSession {
    pub fn connect(t: &FtpTarget) -> Result<Self, String> {
        let epoch = FTP_POOL.epoch(&t.host, t.port);
        Ok(Self {
            stream: connect_and_login(t)?,
            mlsd_unsupported: false,
            mlsd_attempts: 0,
            epoch,
        })
    }

    /// Lists `path` with `MLSD`, or with `LIST` once the server rejected `MLSD` as unsupported
    /// (vsftpd does): a folder scan used to send the doomed `MLSD` again for every folder.
    pub fn list(&mut self, path: &str) -> Result<Vec<FtpDirEntry>, String> {
        let dir = if path.is_empty() { None } else { Some(path) };
        if !self.mlsd_unsupported {
            self.mlsd_attempts += 1;
            match self.stream.mlsd(dir) {
                Ok(lines) => {
                    return Ok(lines
                        .into_iter()
                        .filter_map(|line| ListParser::parse_mlsd(&line).ok())
                        .map(from_list_file)
                        .collect());
                }
                Err(e) => self.mlsd_unsupported = is_unsupported_command(&e),
            }
        }
        let lines = self.stream.list(dir).map_err(|e| e.to_string())?;
        Ok(lines
            .into_iter()
            .filter_map(|line| line.parse::<FtpListFile>().ok())
            .filter(|f| f.name() != "." && f.name() != "..")
            .map(from_list_file)
            .collect())
    }

    /// How many `MLSD` commands this session sent (diagnostics for the integration tests).
    pub fn mlsd_attempts(&self) -> u32 {
        self.mlsd_attempts
    }

    pub fn quit(mut self) {
        let _ = self.stream.quit();
    }
}

/// Breadth-first walk "does this folder hold any playable media?" (see `crate::folder_scan`),
/// reusing one control connection for every folder it lists.
pub fn scan_has_media(
    t: &FtpTarget,
    path: &str,
    cancel: InterruptHandle,
) -> Result<ScanResult, String> {
    if cancel.is_stopped() {
        return Ok(ScanResult::timed_out_assume_has_media());
    }
    let mut session = checkout_or_connect(t)?;
    let result = scan_on(&mut session, path, cancel);
    // A scan that did not finish may have stopped on a listing error: do not pool that session.
    if result.completed_fully {
        checkin(t, session);
    }
    Ok(result)
}

/// `scan_has_media` on an already open session.
pub fn scan_on(session: &mut FtpSession, path: &str, cancel: InterruptHandle) -> ScanResult {
    FolderWalk::new(path.to_string(), cancel).run_blocking(|current: &String| {
        let entries = session.list(current)?;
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
    })
}

/// Fonte de leitura posicional para o Demuxer via custom I/O (T6.3). Mantem
/// uma unica conexao de controle FTP aberta pelo tempo de vida do
/// `PrefetchReader` que envolve isto, mais (no maximo) um stream de dados
/// aberto por vez — ver comentario no topo do arquivo sobre o fast-path de
/// leitura sequencial vs. reconexao via REST+RETR em seeks de verdade.
pub struct FtpFileSource {
    /// `None` only once `Drop` handed the connection back to the pool.
    control: Option<FtpStream>,
    /// Guardado para poder reabrir a conexao de controle do zero em
    /// `reconnect()` sem o chamador precisar reconstruir um `FtpFileSource`
    /// inteiro apos um erro transiente de rede — mesmo padrao de
    /// `SftpFileSource::target` (ver sftp/mod.rs).
    target: FtpTarget,
    path: String,
    size: u64,
    /// Stream de dados atualmente aberto (RETR em andamento), se houver.
    /// Boxed porque o tipo concreto que `suppaftp::FtpStream::retr_as_stream`
    /// devolve (`DataStream<NoTlsStream>`) nao e nomeavel fora da crate
    /// (`NoTlsStream` nao e reexportado publicamente) — so precisamos dele
    /// como `Read`, entao um trait object resolve sem downcast nenhum.
    data: Option<Box<dyn Read + Send>>,
    /// Offset absoluto (no arquivo) do proximo byte que sera lido de `data`.
    /// So valido enquanto `data` for `Some`.
    data_pos: u64,
    /// `true` se o `data` atual ja foi lido ate o fim (RETR natural, servidor
    /// ja mandou "226 Transfer complete") — decide se o fechamento deve
    /// chamar `finalize_retr_stream` (fim normal) ou `abort` (interrompido no
    /// meio, precisa de `ABOR` explicito antes do servidor aceitar outro
    /// comando na conexao de controle).
    data_exhausted: bool,
    /// Set by `open_for_probe`: what the pooled session knew, to rebuild it on drop.
    pooled: Option<(bool, u32, u64)>,
    /// A failed read may leave the control connection dead or desynced; it then stays out of the pool.
    read_failed: bool,
}

impl FtpFileSource {
    pub fn open(t: &FtpTarget) -> Result<Self, String> {
        let control = connect_and_login(t)?;
        Self::open_on(t, control, None)
    }

    /// Like `open`, on a control connection from the pool shared with listings and folder scans,
    /// so a thumbnail probe skips the connect and login. The connection goes back to the pool on
    /// drop only when no transfer is half-read: an abandoned RETR leaves replies on the control
    /// connection that the next command would read.
    pub fn open_for_probe(t: &FtpTarget) -> Result<Self, String> {
        let session = checkout_or_connect(t)?;
        let pooled = Some((
            session.mlsd_unsupported,
            session.mlsd_attempts,
            session.epoch,
        ));
        Self::open_on(t, session.stream, pooled)
    }

    fn open_on(
        t: &FtpTarget,
        mut control: FtpStream,
        pooled: Option<(bool, u32, u64)>,
    ) -> Result<Self, String> {
        let size = control.size(&t.path).map_err(|e| e.to_string())? as u64;
        Ok(Self {
            control: Some(control),
            target: t.clone(),
            path: t.path.clone(),
            size,
            data: None,
            data_pos: 0,
            data_exhausted: false,
            pooled,
            read_failed: false,
        })
    }

    /// Reabre a conexao de controle do zero, no mesmo caminho — mesmo padrao
    /// de `SftpFileSource::reconnect` (sftp/mod.rs). A conexao antiga
    /// provavelmente ja caiu, entao so descarta o estado velho (sem tentar um
    /// `close_data_stream`/`quit` "limpo", que exigiria a conexao ainda viva).
    fn reconnect(&mut self) -> Result<(), String> {
        log::warn!("FtpFileSource: reconectando apos falha de leitura");
        self.pooled = None;
        self.data = None;
        self.data_exhausted = false;
        self.control = None;
        self.control = Some(connect_and_login(&self.target)?);
        self.data_pos = 0;
        Ok(())
    }

    /// Fecha o stream de dados atual (se houver). Em suppaftp 12+, o
    /// `TransferStream` implementa `Drop` que encerra o socket de dados e
    /// lê a resposta de conclusão (`226`) da conexão de controle automaticamente,
    /// garantindo que o canal de controle continue sincronizado.
    fn close_data_stream(&mut self) {
        let _ = self.data.take();
        self.data_exhausted = false;
    }

    /// Abre um novo stream de dados a partir de `offset` — `REST offset` (se
    /// `offset > 0`) seguido de `RETR`. Isto e a "reconexao" cara mencionada
    /// no doc (secao 6): so deve ser chamada quando o offset pedido realmente
    /// difere do que ja esta aberto.
    fn open_data_stream(&mut self, offset: u64) -> io::Result<()> {
        let control = self
            .control
            .as_mut()
            .ok_or_else(|| io::Error::other("FtpFileSource ja fechado"))?;
        if offset > 0 {
            control
                .resume_transfer(offset as usize)
                .map_err(|e| io::Error::other(e.to_string()))?;
        }
        let stream = control
            .retr_as_stream(&self.path)
            .map_err(|e| io::Error::other(e.to_string()))?;
        self.data = Some(Box::new(stream));
        self.data_pos = offset;
        self.data_exhausted = false;
        Ok(())
    }

    fn try_read_range(&mut self, offset: u64, buf: &mut [u8]) -> io::Result<usize> {
        if buf.is_empty() || offset >= self.size {
            return Ok(0);
        }

        let needs_reopen = match &self.data {
            None => true,
            Some(_) => self.data_pos != offset,
        };
        if needs_reopen {
            // Fast-path: leitura sequencial (offset contiguo) NAO cai aqui —
            // so seeks de verdade pagam o custo de REST+RETR. Ver comentario
            // no topo do arquivo.
            self.close_data_stream();
            self.open_data_stream(offset)?;
        }

        // Um unico Read::read() pode short-read (comportamento normal de
        // socket TCP) — sem o loop, isso devolvia bem menos do que o bloco
        // de 4-12MB que o PrefetchReader pediu, multiplicando refills.
        let stream = self.data.as_mut().expect("acabamos de abrir o stream");
        let mut total = 0usize;
        while total < buf.len() {
            let n = stream.read(&mut buf[total..])?;
            if n == 0 {
                self.data_exhausted = true;
                break;
            }
            total += n;
        }
        self.data_pos += total as u64;
        Ok(total)
    }
}

impl RangeSource for FtpFileSource {
    fn read_range(&mut self, offset: u64, buf: &mut [u8]) -> io::Result<usize> {
        // Conexao provavelmente caiu (timeout/idle do servidor, doc secao 6)
        // — reconecta do zero e tenta a MESMA leitura de novo, com backoff
        // com jitter entre tentativas (ver FTP_CHUNK_RETRY_ATTEMPTS acima)
        // em vez de um unico retry instantaneo como antes.
        let mut last_err = match self.try_read_range(offset, buf) {
            Ok(n) => return Ok(n),
            Err(e) => {
                self.read_failed = true;
                e
            }
        };
        for attempt in 1..=FTP_CHUNK_RETRY_ATTEMPTS {
            log::warn!(
                "FTP: leitura falhou ({last_err}), reconectando e retentando (tentativa {attempt}/{FTP_CHUNK_RETRY_ATTEMPTS})"
            );
            std::thread::sleep(media_logic::retry_backoff::backoff_with_jitter(
                attempt,
                FTP_CHUNK_RETRY_BACKOFF_BASE,
                FTP_CHUNK_RETRY_BACKOFF_CAP,
                crate::retry::cheap_rand_unit(),
            ));
            if let Err(e) = self.reconnect() {
                last_err = io::Error::other(e);
                continue;
            }
            match self.try_read_range(offset, buf) {
                Ok(n) => return Ok(n),
                Err(e) => last_err = e,
            }
        }
        Err(last_err)
    }

    fn len(&self) -> Option<u64> {
        Some(self.size)
    }
}

impl Drop for FtpFileSource {
    fn drop(&mut self) {
        // A transfer read to the end leaves only its 226 on the control connection, which
        // closing the data stream consumes; one abandoned half-way or errored stays out of the pool.
        let reusable = !self.read_failed
            && (self.data.is_none() || self.data_exhausted || self.data_pos >= self.size);
        // Fecha o RETR em andamento (se houver) de forma limpa antes de
        // derrubar a conexao de controle, pelo mesmo motivo do Drop de
        // `SmbFileSource`: nao deixar o servidor so descobrir via timeout.
        self.close_data_stream();
        if let Some((mlsd_unsupported, mlsd_attempts, epoch)) = self.pooled.take()
            && reusable
            && let Some(stream) = self.control.take()
        {
            checkin(
                &self.target,
                FtpSession {
                    stream,
                    mlsd_unsupported,
                    mlsd_attempts,
                    epoch,
                },
            );
            return;
        }
        if let Some(mut control) = self.control.take() {
            let _ = control.quit();
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use suppaftp::types::Response;

    fn reply(status: Status) -> FtpError {
        FtpError::UnexpectedResponse(Response::new(status, Vec::new()))
    }

    // Only "this server has no MLSD" may switch the session to LIST for good; a 550 is about one
    // folder, and a dropped connection says nothing about the command.
    #[test]
    fn only_unknown_or_unimplemented_command_replies_mark_mlsd_unsupported() {
        assert!(is_unsupported_command(&reply(Status::BadCommand)));
        assert!(is_unsupported_command(&reply(Status::NotImplemented)));
        assert!(!is_unsupported_command(&reply(Status::FileUnavailable)));
        assert!(!is_unsupported_command(&FtpError::ConnectionError(
            io::Error::other("reset")
        )));
    }

    // A pooled FtpFileSource whose read fails and whose reconnect fails (leaving `data == None`
    // before drop) must never put the broken control connection back into `FTP_POOL`.
    #[test]
    fn failed_read_and_reconnect_never_returns_the_control_stream_to_the_pool() {
        use std::io::{BufRead, BufReader, Write};
        use std::net::TcpListener;
        use std::sync::Arc;
        use std::sync::atomic::{AtomicBool, Ordering};

        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let port = listener.local_addr().unwrap().port();
        let accept_once = Arc::new(AtomicBool::new(true));
        let flag = accept_once.clone();
        std::thread::spawn(move || {
            for stream in listener.incoming().flatten() {
                if !flag.swap(false, Ordering::SeqCst) {
                    drop(stream);
                    continue;
                }
                let mut writer = stream.try_clone().unwrap();
                let mut reader = BufReader::new(stream);
                let _ = writer.write_all(b"220 fake\r\n");
                let mut line = String::new();
                while reader.read_line(&mut line).unwrap_or(0) > 0 {
                    let cmd = line.trim().to_string();
                    line.clear();
                    if cmd.starts_with("USER") {
                        let _ = writer.write_all(b"331 ok\r\n");
                    } else if cmd.starts_with("PASS") {
                        let _ = writer.write_all(b"230 ok\r\n");
                    } else if cmd.starts_with("TYPE") {
                        let _ = writer.write_all(b"200 ok\r\n");
                    } else if cmd.starts_with("SIZE") {
                        let _ = writer.write_all(b"213 1024\r\n");
                    } else if cmd.starts_with("PASV") {
                        let _ = writer.write_all(b"421 service closing\r\n");
                        break;
                    } else {
                        let _ = writer.write_all(b"200 ok\r\n");
                    }
                }
            }
        });

        let target = FtpTarget {
            host: "127.0.0.1".into(),
            port,
            username: "u".into(),
            password: "p".into(),
            path: "movie.mp4".into(),
        };
        let key = pool_key(&target);
        {
            let mut src = FtpFileSource::open_for_probe(&target).unwrap();
            let mut buf = [0u8; 64];
            assert!(src.read_range(0, &mut buf).is_err());
        }
        let (rechecked_out, _) = FTP_POOL.checkout(&key);
        assert!(
            rechecked_out.is_none(),
            "a broken control stream must never go back into FTP_POOL"
        );
        close_pooled_sessions("127.0.0.1", port);
    }
}
