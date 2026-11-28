//! Cliente HTTP(S) para playback via URL — T7.1/T7.2.
//!
//! **Achado critico desta sessao**: o `libavformat.so` empacotado neste
//! projeto (`ffmpeg-android-maker`) foi compilado SEM nenhum backend TLS
//! (`CONFIG_MBEDTLS=0`, `CONFIG_GNUTLS=0`, `CONFIG_OPENSSL=0` em
//! `ffmpeg-android-maker/sources/ffmpeg/ffmpeg-8.1.2/config.h`) — logo
//! `CONFIG_HTTPS_PROTOCOL` e `CONFIG_TLS_PROTOCOL` tambem ficaram
//! desabilitados (confirmado em `ffbuild/config.mak`, marcados com `!`, e no
//! `url_protocols[]` gerado em `libavformat/protocol_list.c`: `ff_https_protocol`
//! nao aparece na lista, so `ff_http_protocol`). Ou seja: **`http://` puro
//! funciona nativamente** via `ffmpeg::format::input()` (protocolo `http`
//! registrado, com suporte a range requests do proprio libavformat), mas
//! **`https://` NAO funciona nativamente** — precisa do custom I/O implementado
//! aqui (`HttpsRangeSource` + `crate::prefetch::PrefetchReader`), que faz o
//! TLS inteiramente do lado Rust via `reqwest`/rustls, sem depender de
//! nenhum suporte TLS do FFmpeg. Isso e o oposto do que a tarefa original
//! especulava (que https funcionaria nativamente) — verificado direto no
//! binario, nao assumido.

use crate::chunking::split_range;
use crate::prefetch::RangeSource;
use std::collections::HashMap;
use std::io;
use std::sync::{LazyLock, Mutex, OnceLock};
use std::time::Duration;

/// Tamanho de cada sub-GET concorrente dentro de um `read_range` (T7.2,
/// otimizacao desta sessao — ver `crate::chunking`). HTTP/1.1 nao multiplexa
/// requests numa unica conexao como SMB2/SFTP, mas `reqwest::blocking::Client`
/// e `Clone` com pool de conexoes compartilhado (documentado pela propria
/// crate como seguro para reuso concorrente sem precisar de `Arc` externo) —
/// entao varias GETs `Range` em paralelo, cada uma na sua conexao do pool, e
/// o caminho estabelecido para paralelizar download por range em HTTP puro.
const HTTP_CONCURRENT_CHUNK_SIZE: u32 = 2 * 1024 * 1024;

/// Quantas threads/GETs concorrentes no maximo por vez — mesmo raciocinio do
/// `SFTP_MAX_CONCURRENT_CHUNKS` (`crate::sftp`): limitar o burst de OS
/// threads (`std::thread::scope` spawna uma por chunk) reduz a contencao com
/// a thread de decode e evita depender de um numero de conexoes simultaneas
/// que o servidor/roteador domestico nao necessariamente aguenta bem.
const HTTP_MAX_CONCURRENT_CHUNKS: usize = 4;

/// Paridade com `SFTP_CHUNK_RETRY_ATTEMPTS` (`crate::sftp`)/`SMB_CHUNK_RETRY_ATTEMPTS`
/// (`crate::smb`): repete SO os chunks que falharam com um erro de verdade
/// antes de desistir do lote inteiro — uma unica GET falhando (soluco
/// transitorio de rede/servidor) nao precisa mais derrubar o `read_range`
/// inteiro, que ate aqui era o unico dos tres protocolos sem essa rede de
/// seguranca.
const HTTP_CHUNK_RETRY_ATTEMPTS: u32 = 2;
const HTTP_CHUNK_RETRY_BACKOFF_BASE: Duration = Duration::from_millis(200);
const HTTP_CHUNK_RETRY_BACKOFF_CAP: Duration = Duration::from_secs(2);

#[derive(Debug, Clone)]
pub struct HttpCapabilities {
    pub reachable: bool,
    pub status: u16,
    /// `true` se o servidor aceita range requests (`Accept-Ranges: bytes`,
    /// ou respondeu 206 a um `GET` com `Range`) — se `false`, seek nao vai
    /// funcionar (doc, secao 7, aviso explicito) e a UI deve avisar o
    /// usuario ANTES de comecar a tocar.
    pub seekable: bool,
    pub content_length: Option<u64>,
    pub error: Option<String>,
}

fn bundled_roots() -> &'static [reqwest::Certificate] {
    static ROOTS: OnceLock<Vec<reqwest::Certificate>> = OnceLock::new();
    ROOTS.get_or_init(|| {
        webpki_root_certs::TLS_SERVER_ROOT_CERTS
            .iter()
            .filter_map(|der| reqwest::Certificate::from_der(der).ok())
            .collect()
    })
}

/// `tls_certs_only` keeps reqwest 0.13 off `rustls-platform-verifier`, which on
/// Android needs a JNI init with the app context that this app never does.
pub(crate) fn client_builder() -> reqwest::blocking::ClientBuilder {
    reqwest::blocking::Client::builder().tls_certs_only(bundled_roots().iter().cloned())
}

pub(crate) fn request_timeout() -> Duration {
    crate::connect_timeout().max(Duration::from_secs(20))
}

/// Who a blocking client is for; two roles never share a client.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub(crate) enum ClientRole {
    /// `https://` URLs: `probe` and `HttpsRangeSource`.
    HttpsUrl,
    Webdav {
        accept_invalid_certs: bool,
    },
    /// No `User-Agent`: media servers pick a renderer profile from it.
    Dlna,
}

/// A client of its own, for playback (see `shared_client`).
pub(crate) fn dedicated_client(role: ClientRole) -> Result<reqwest::blocking::Client, String> {
    #[allow(unused_mut)] // "mut" so e usado com a feature "integration-tests" habilitada
    let mut builder = client_builder()
        .connect_timeout(crate::connect_timeout())
        .timeout(request_timeout());
    if role != ClientRole::Dlna {
        // T7.1 "custom headers": User-Agent fixo por enquanto — a API aqui
        // aceita headers arbitrarios (ver `HttpsRangeSource::new`), mas nao
        // ha UI para o usuario customizar User-Agent/Referer nesta sessao.
        builder = builder.user_agent("VRMultimediaPlayer/0.1");
    }
    if let ClientRole::Webdav {
        accept_invalid_certs: true,
    } = role
    {
        builder = builder.tls_danger_accept_invalid_certs(true);
    }

    // Feature de cargo, nunca habilitada no build de producao (app/build.gradle.kts
    // nao ativa "integration-tests" em nenhum profile): permite que os testes de
    // integracao em `tests/https_integration.rs` confiem no certificado
    // auto-assinado do container `https-test` (ver docker/network-tests/), para
    // exercitar este mesmo cliente — o codigo de producao de verdade —
    // contra um servidor HTTPS real em vez de so mocks in-process. Fora dessa
    // feature, este bloco nem compila; nao ha superficie de risco em producao.
    #[cfg(feature = "integration-tests")]
    if role == ClientRole::HttpsUrl
        && let Ok(ca_path) = std::env::var("VRPLAYER_TEST_CA_CERT")
    {
        let pem = std::fs::read(&ca_path)
            .map_err(|e| format!("falha ao ler VRPLAYER_TEST_CA_CERT ({ca_path}): {e}"))?;
        let cert = reqwest::Certificate::from_pem(&pem).map_err(|e| e.to_string())?;
        builder = builder.tls_certs_merge([cert]);
    }

    builder.build().map_err(|e| e.to_string())
}

type ClientKey = (ClientRole, u64);

static SHARED_CLIENTS: LazyLock<Mutex<HashMap<ClientKey, reqwest::blocking::Client>>> =
    LazyLock::new(|| Mutex::new(HashMap::new()));

#[cfg(test)]
static SHARED_CLIENT_BUILDS: LazyLock<Mutex<HashMap<ClientKey, usize>>> =
    LazyLock::new(|| Mutex::new(HashMap::new()));

/// One client per role and connect timeout, shared by every short-lived caller (listings,
/// folder scans, DLNA, thumbnail probes). Each `reqwest::blocking::Client` holds a connection
/// pool and spawns its own runtime thread, and building one clones the 140+ bundled root
/// certificates, so creating one per call paid a thread, the certificates and a TLS handshake
/// every time. Playback keeps a dedicated client (`HttpsRangeSource::new`,
/// `WebdavFileSource::open`) so its reads never queue behind other traffic on a shared thread.
pub(crate) fn shared_client(role: ClientRole) -> Result<reqwest::blocking::Client, String> {
    let key = (role, crate::get_connect_timeout_secs());
    let mut clients = SHARED_CLIENTS
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner);
    if let Some(client) = clients.get(&key) {
        return Ok(client.clone());
    }
    let client = dedicated_client(role)?;
    #[cfg(test)]
    {
        *SHARED_CLIENT_BUILDS.lock().unwrap().entry(key).or_default() += 1;
    }
    clients.insert(key, client.clone());
    Ok(client)
}

#[cfg(test)]
pub(crate) fn max_shared_client_builds_per_key() -> usize {
    SHARED_CLIENT_BUILDS
        .lock()
        .unwrap()
        .values()
        .copied()
        .max()
        .unwrap_or(0)
}

fn parse_content_range_total(headers: &reqwest::header::HeaderMap) -> Option<u64> {
    // Content-Range: bytes 0-0/12345
    let v = headers.get(reqwest::header::CONTENT_RANGE)?.to_str().ok()?;
    v.rsplit('/').next()?.parse::<u64>().ok()
}

/// Le o header `Content-Length` diretamente, em vez de usar
/// `reqwest::Response::content_length()`.
///
/// **Bug real encontrado ao escrever os testes desta funcao com um servidor
/// mock** (nunca teria aparecido so lendo o codigo ou testando manualmente
/// sem prestar atencao ao valor retornado): a doc do proprio reqwest diz
/// explicitamente que `content_length()` reflete o tamanho do *corpo da
/// resposta transferido*, nao o header — e uma resposta a HEAD nunca tem
/// corpo. Na pratica isso fazia o branch de HEAD do `probe()` (abaixo)
/// reportar `content_length: Some(0)` para QUALQUER servidor, mesmo um que
/// respondesse corretamente `Content-Length: 123456` no HEAD — o que por
/// sua vez fazia `HttpsRangeSource::read_range` achar que qualquer offset
/// estava "alem do fim do arquivo" e devolver 0 bytes silenciosamente.
fn parse_content_length_header(headers: &reqwest::header::HeaderMap) -> Option<u64> {
    headers
        .get(reqwest::header::CONTENT_LENGTH)?
        .to_str()
        .ok()?
        .parse::<u64>()
        .ok()
}

/// Probe HEAD-based (T7.1): descobre se o servidor suporta range requests e
/// o tamanho do arquivo ANTES de comecar a tocar, para a UI poder avisar
/// que seek nao vai funcionar. Alguns servidores nao aceitam HEAD
/// (405/501); nesse caso cai para um GET com `Range: bytes=0-0` e usa o
/// status/headers da resposta (mais confiavel que o header `Accept-Ranges`
/// sozinho, que alguns servidores omitem mesmo suportando ranges).
pub fn probe(url: &str) -> HttpCapabilities {
    let client = match shared_client(ClientRole::HttpsUrl) {
        Ok(c) => c,
        Err(e) => {
            return HttpCapabilities {
                reachable: false,
                status: 0,
                seekable: false,
                content_length: None,
                error: Some(e),
            };
        }
    };

    if let Ok(resp) = client.head(url).send()
        && resp.status().is_success()
    {
        let seekable = resp
            .headers()
            .get(reqwest::header::ACCEPT_RANGES)
            .map(|v| v.to_str().unwrap_or("").eq_ignore_ascii_case("bytes"))
            .unwrap_or(false);
        let content_length = parse_content_length_header(resp.headers());
        return HttpCapabilities {
            reachable: true,
            status: resp.status().as_u16(),
            seekable,
            content_length,
            error: None,
        };
    }

    match client
        .get(url)
        .header(reqwest::header::RANGE, "bytes=0-0")
        .send()
    {
        Ok(resp) => {
            let status = resp.status().as_u16();
            let seekable = status == 206;
            let content_length = parse_content_range_total(resp.headers())
                .or_else(|| parse_content_length_header(resp.headers()))
                .or_else(|| resp.content_length());
            let reachable = resp.status().is_success() || status == 206;
            HttpCapabilities {
                reachable,
                status,
                seekable,
                content_length,
                error: None,
            }
        }
        Err(e) => HttpCapabilities {
            reachable: false,
            status: 0,
            seekable: false,
            content_length: None,
            error: Some(e.to_string()),
        },
    }
}

/// `RangeSource` para HTTPS: cada `read_range` e um `GET` com header `Range`
/// separado (a `PrefetchReader` amortiza isso para blocos de 4MB, entao nao
/// e um request por leitura de 32KB do FFmpeg). Requer que o servidor
/// suporte ranges — sem isso o custom I/O nao teria como fazer seek, entao
/// `new()` falha cedo com uma mensagem clara em vez de deixar o Demuxer
/// travar depois.
pub struct HttpsRangeSource {
    client: reqwest::blocking::Client,
    url: String,
    len: u64,
}

impl HttpsRangeSource {
    pub fn new(url: &str) -> Result<Self, String> {
        Self::open_with(url, || dedicated_client(ClientRole::HttpsUrl))
    }

    /// Like `new`, on the shared client: for thumbnail and metadata probes, which read a few
    /// blocks and close.
    pub fn new_for_probe(url: &str) -> Result<Self, String> {
        Self::open_with(url, || shared_client(ClientRole::HttpsUrl))
    }

    fn open_with(
        url: &str,
        client: impl FnOnce() -> Result<reqwest::blocking::Client, String>,
    ) -> Result<Self, String> {
        let caps = probe(url);
        if !caps.reachable {
            return Err(caps
                .error
                .unwrap_or_else(|| format!("URL inacessivel (status {})", caps.status)));
        }
        if !caps.seekable {
            return Err(
                "Servidor nao suporta range requests (Accept-Ranges: bytes) — necessario para o \
                 custom I/O de HTTPS usado neste app, ja que o libavformat empacotado nao tem TLS. \
                 Download progressivo sem seek nao foi implementado (fora do escopo desta sessao)."
                    .to_string(),
            );
        }
        let len = caps.content_length.ok_or_else(|| {
            "Content-Length desconhecido — nao da para alocar o buffer de leitura".to_string()
        })?;
        Ok(Self {
            client: client()?,
            url: url.to_string(),
            len,
        })
    }
}

/// Uma GET com `Range` para `[offset, offset+len)`. Extraida de `read_range`
/// para poder ser chamada de dentro de threads escopadas (`fetch_range` nao
/// captura `self`, so as pecas que precisa).
fn fetch_range(
    client: &reqwest::blocking::Client,
    url: &str,
    offset: u64,
    len: u32,
) -> io::Result<Vec<u8>> {
    let end = offset + len as u64 - 1;
    let range = format!("bytes={offset}-{end}");
    let resp = client
        .get(url)
        .header(reqwest::header::RANGE, range)
        .send()
        .map_err(|e| io::Error::other(e.to_string()))?;
    let status = resp.status();
    if status.as_u16() != 206 && !status.is_success() {
        return Err(io::Error::other(format!(
            "HTTP {status} ao ler range de {offset}"
        )));
    }
    resp.bytes()
        .map(|b| b.to_vec())
        .map_err(|e| io::Error::other(e.to_string()))
}

impl RangeSource for HttpsRangeSource {
    fn read_range(&mut self, offset: u64, buf: &mut [u8]) -> io::Result<usize> {
        if offset >= self.len || buf.is_empty() {
            return Ok(0);
        }
        let want = ((self.len - offset).min(buf.len() as u64)) as u32;
        let chunks = split_range(offset, want, HTTP_CONCURRENT_CHUNK_SIZE);

        let mut total = 0usize;
        'batches: for batch in chunks.chunks(HTTP_MAX_CONCURRENT_CHUNKS) {
            let mut results: Vec<io::Result<Vec<u8>>> = Vec::with_capacity(batch.len());
            std::thread::scope(|scope| {
                let handles: Vec<_> = batch
                    .iter()
                    .map(|&(chunk_offset, chunk_len)| {
                        let client = self.client.clone();
                        let url = self.url.clone();
                        scope.spawn(move || fetch_range(&client, &url, chunk_offset, chunk_len))
                    })
                    .collect();
                for handle in handles {
                    results.push(handle.join().unwrap_or_else(|_| {
                        Err(io::Error::other("thread de leitura HTTP entrou em panico"))
                    }));
                }
            });

            for attempt in 1..=HTTP_CHUNK_RETRY_ATTEMPTS {
                let retry_slots: Vec<usize> = results
                    .iter()
                    .enumerate()
                    .filter_map(|(i, r)| if r.is_err() { Some(i) } else { None })
                    .collect();
                if retry_slots.is_empty() {
                    break;
                }
                log::warn!(
                    "HTTP: retentando {} chunk(s) falhos (tentativa {attempt}/{HTTP_CHUNK_RETRY_ATTEMPTS})",
                    retry_slots.len()
                );
                std::thread::sleep(media_logic::retry_backoff::backoff_with_jitter(
                    attempt,
                    HTTP_CHUNK_RETRY_BACKOFF_BASE,
                    HTTP_CHUNK_RETRY_BACKOFF_CAP,
                    crate::retry::cheap_rand_unit(),
                ));
                let retried: Vec<io::Result<Vec<u8>>> = std::thread::scope(|scope| {
                    let handles: Vec<_> = retry_slots
                        .iter()
                        .map(|&i| {
                            let (chunk_offset, chunk_len) = batch[i];
                            let client = self.client.clone();
                            let url = self.url.clone();
                            scope.spawn(move || fetch_range(&client, &url, chunk_offset, chunk_len))
                        })
                        .collect();
                    handles
                        .into_iter()
                        .map(|h| {
                            h.join().unwrap_or_else(|_| {
                                Err(io::Error::other("thread de leitura HTTP entrou em panico"))
                            })
                        })
                        .collect()
                });
                for (slot, result) in retry_slots.into_iter().zip(retried) {
                    results[slot] = result;
                }
            }

            for (idx, result) in results.into_iter().enumerate() {
                let data = result?;
                let (chunk_offset, chunk_len) = batch[idx];
                let start_in_buf = (chunk_offset - offset) as usize;
                let n = data.len();
                buf[start_in_buf..start_in_buf + n].copy_from_slice(&data[..n]);
                total += n;
                if n < chunk_len as usize {
                    // Curto por EOF/corrida rara — chunks seguintes (se buscados)
                    // nao formam um prefixo contiguo confiavel, para aqui.
                    break 'batches;
                }
            }
        }
        Ok(total)
    }

    fn len(&self) -> Option<u64> {
        Some(self.len)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use httpmock::prelude::*;

    #[test]
    fn client_builder_uses_every_bundled_mozilla_root() {
        assert_eq!(
            bundled_roots().len(),
            webpki_root_certs::TLS_SERVER_ROOT_CERTS.len()
        );
        assert!(client_builder().build().is_ok());
    }

    // Listings, folder scans, DLNA browsing and probes used to build a client per call: a new
    // runtime thread, a copy of every bundled root certificate and a cold connection pool.
    #[test]
    fn webdav_dlna_and_probe_callers_reuse_one_client_per_configuration() {
        let webdav = crate::webdav::WebdavTarget {
            host: "nas.local".into(),
            port: 443,
            use_https: true,
            accept_invalid_certs: true,
            base_path: String::new(),
            file_path: String::new(),
            username: String::new(),
            password: String::new(),
        };
        for _ in 0..20 {
            crate::webdav::create_client(&webdav).unwrap();
            shared_client(ClientRole::Dlna).unwrap();
            shared_client(ClientRole::HttpsUrl).unwrap();
        }
        assert_eq!(max_shared_client_builds_per_key(), 1);
    }

    /// Servidor que responde HEAD normalmente e anuncia suporte a range
    /// requests via `Accept-Ranges: bytes` — o caminho feliz mais comum
    /// (ex: Nginx/Apache/S3 servindo um arquivo estatico).
    #[test]
    fn probe_detects_seekable_via_head() {
        let server = MockServer::start();
        let mock = server.mock(|when, then| {
            when.method("HEAD").path("/video.mp4");
            then.status(200)
                .header("Accept-Ranges", "bytes")
                .header("Content-Length", "123456");
        });

        let caps = probe(&server.url("/video.mp4"));

        mock.assert();
        assert!(caps.reachable);
        assert!(caps.seekable);
        assert_eq!(caps.content_length, Some(123456));
        assert_eq!(caps.status, 200);
    }

    /// Servidor que responde 200 no HEAD mas sem `Accept-Ranges` — deve ser
    /// reportado como nao-seekable (a UI avisa o usuario, T7.1).
    #[test]
    fn probe_detects_non_seekable_when_no_accept_ranges_header() {
        let server = MockServer::start();
        server.mock(|when, then| {
            when.method("HEAD").path("/video.mp4");
            then.status(200).header("Content-Length", "999");
        });

        let caps = probe(&server.url("/video.mp4"));

        assert!(caps.reachable);
        assert!(!caps.seekable);
    }

    /// Alguns servidores nao aceitam HEAD (405/501) — o probe deve cair
    /// para GET com `Range: bytes=0-0` e usar o status 206 como sinal de
    /// que ranges sao suportados (ver doc do `probe`).
    #[test]
    fn probe_falls_back_to_range_get_when_head_not_allowed() {
        let server = MockServer::start();
        server.mock(|when, then| {
            when.method("HEAD").path("/video.mp4");
            then.status(405);
        });
        server.mock(|when, then| {
            when.method("GET")
                .path("/video.mp4")
                .header("Range", "bytes=0-0");
            then.status(206).header("Content-Range", "bytes 0-0/5000");
        });

        let caps = probe(&server.url("/video.mp4"));

        assert!(caps.reachable);
        assert!(caps.seekable);
        assert_eq!(caps.content_length, Some(5000));
        assert_eq!(caps.status, 206);
    }

    /// Servidor inalcancavel (porta fechada) — probe nao deve entrar em
    /// pânico, so reportar `reachable: false`.
    #[test]
    fn probe_reports_unreachable_server() {
        // Porta improvavel de estar escutando algo neste host de CI/dev.
        let caps = probe("http://127.0.0.1:1/video.mp4");

        assert!(!caps.reachable);
        assert!(!caps.seekable);
    }

    #[test]
    fn https_range_source_fails_fast_when_server_lacks_range_support() {
        let server = MockServer::start();
        server.mock(|when, then| {
            when.method("HEAD").path("/video.mp4");
            then.status(200).header("Content-Length", "1000");
            // Sem Accept-Ranges: bytes.
        });

        let result = HttpsRangeSource::new(&server.url("/video.mp4"));

        match result {
            Err(msg) => assert!(msg.contains("range"), "unexpected error message: {msg}"),
            Ok(_) => panic!("expected HttpsRangeSource::new to fail without range support"),
        }
    }

    #[test]
    fn https_range_source_reads_requested_byte_range() {
        let server = MockServer::start();
        server.mock(|when, then| {
            when.method("HEAD").path("/video.mp4");
            then.status(200)
                .header("Accept-Ranges", "bytes")
                .header("Content-Length", "10");
        });
        server.mock(|when, then| {
            when.method("GET")
                .path("/video.mp4")
                .header("Range", "bytes=2-5");
            then.status(206).body(b"CDEF");
        });

        let mut source = HttpsRangeSource::new(&server.url("/video.mp4")).unwrap();
        let mut buf = [0u8; 4];
        let n = source.read_range(2, &mut buf).unwrap();

        assert_eq!(n, 4);
        assert_eq!(&buf, b"CDEF");
    }

    #[test]
    fn https_range_source_read_past_end_returns_zero() {
        let server = MockServer::start();
        server.mock(|when, then| {
            when.method("HEAD").path("/video.mp4");
            then.status(200)
                .header("Accept-Ranges", "bytes")
                .header("Content-Length", "10");
        });

        let mut source = HttpsRangeSource::new(&server.url("/video.mp4")).unwrap();
        let mut buf = [0u8; 4];
        let n = source.read_range(10, &mut buf).unwrap();

        assert_eq!(n, 0);
    }
}
