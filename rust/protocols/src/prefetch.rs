//! Cache de leitura em blocos grandes para fontes de dados remotas (SMB,
//! SFTP, HTTP, FTP) — T6.3/T7.2, redesenhado nesta sessao (investigacao de
//! degradacao de throughput em streaming SFTP 8K60, ver
//! docs/DEBUGGING.md/PHASE-0.1-MVP.md secao 6) para read-ahead REAL em
//! background.
//!
//! O `AVIOContext` do FFmpeg (via `StreamIo` do `ffmpeg-next`) le em
//! pedacos de ~32KB por vez, e o Demuxer faz MUITOS seeks (doc, secoes 6/7:
//! MKV com cues no final do arquivo). Cada leitura/seek numa fonte "crua"
//! (SMB, SFTP, HTTP ou FTP) vira um round-trip de rede. Este modulo amortiza
//! isso de duas formas combinadas:
//!
//! 1. Blocos grandes (padrao 4MB local, 12MB no Demuxer para 8K/60 — ver
//!    `core/src/demuxer.rs`): ao ocorrer um cache-miss, le um bloco inteiro
//!    de uma vez, e serve leituras subsequentes dentro dele direto da
//!    memoria.
//! 2. Read-ahead assincrono de verdade: uma thread de background dedicada
//!    possui a `RangeSource` e busca o PROXIMO bloco sequencial enquanto o
//!    bloco atual ainda esta sendo consumido (decodificado) pela thread
//!    principal. Para o padrao de acesso comum durante playback (leitura
//!    sequencial, fora dos seeks pontuais de cues) isso sobrepoe o RTT de
//!    rede ao tempo de consumo em vez de soma-los — a versao anterior deste
//!    modulo era um cache "pull" puro (buscava o bloco seguinte so quando o
//!    atual acabava), documentado explicitamente como NAO fazendo isso; essa
//!    limitacao era o principal suspeito da degradacao de throughput
//!    observada em SFTP sob 8K60 e foi corrigida aqui.
//!
//! Besides the current block, the last `MAX_CACHED_BLOCKS - 1` blocks stay cached (LRU), so a
//! demuxer alternating between distant regions (audio and video of a non-interleaved MP4) is
//! served from memory instead of refetching. A seek outside every cached block waits for the
//! in-flight prefetch (there is no cooperative cancellation of a network read already under way)
//! and keeps its block in that LRU. See `PrefetchReader::ensure_cache`.
//!
//! O primeiro bloco pos-seek (miss nao-sequencial, sincrono) usa
//! `seek_block_size` em vez do `block_size` cheio — blocos seguintes
//! (prefetch especulativo, leitura sequencial confirmada) voltam ao cheio.
//!
//! Refinamento desta sessao (investigacao da regressao 30fps->10fps
//! documentada em docs/NETWORK-IO-PERFORMANCE.md): apos um miss
//! NAO-sequencial (seek de verdade), `ensure_cache` NAO dispara mais o
//! prefetch especulativo do proximo bloco imediatamente — so no acesso
//! SEGUINTE, se ele confirmar que a leitura continua dentro do bloco que o
//! seek acabou de instalar. Um seek isolado seguido de leitura sequencial
//! ainda ganha read-ahead (soo adiado por um passo); uma sequencia de seeks
//! encadeados (probe do container, cues no fim do arquivo, ou o usuario
//! arrastando a barra) para de pagar por um prefetch que o proximo seek so
//! ia descartar de qualquer forma.

use std::collections::VecDeque;
use std::io::{self, Read, Seek, SeekFrom};
use std::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, Ordering};
use std::sync::mpsc::{self, Receiver, Sender};
use std::sync::{Arc, Mutex};
use std::thread::JoinHandle;

/// Flag global de estresse térmico (T14.1/T14.2 `PAUSE_PREFETCH`).
/// Quando ativada (nível MODERATE ou superior), pausa a pre-busca especulativa
/// em segundo plano para aliviar CPU / tráfego de rede concorrente.
static THERMAL_THROTTLE_ACTIVE: AtomicBool = AtomicBool::new(false);

pub fn set_thermal_throttle_active(active: bool) {
    THERMAL_THROTTLE_ACTIVE.store(active, Ordering::Relaxed);
}

pub fn is_thermal_throttle_active() -> bool {
    THERMAL_THROTTLE_ACTIVE.load(Ordering::Relaxed)
}

/// Contadores de instrumentacao do `PrefetchReader` (docs/DEBUGGING.md),
/// expostos via `PrefetchReader::stats()` — quem pega o `Arc` pode fazer
/// polling de fora sem tocar os canais de comando/resultado. So atualizados
/// nos limites de bloco (dentro da thread de background), entao nao custam
/// nada por `read()`.
#[derive(Default)]
pub struct PrefetchStats {
    /// Bytes recebidos da rede, soma cumulativa de todo bloco buscado —
    /// inclusive blocos descartados por seek (reflete trafego real gerado,
    /// nao bytes uteis entregues ao chamador).
    pub bytes_fetched: AtomicU64,
    /// Duracao do ULTIMO fetch de bloco completo, em microssegundos.
    pub last_fetch_us: AtomicU64,
    /// Bytes delivered by the LAST successful block fetch (pairs with `last_fetch_us`).
    pub last_fetch_bytes: AtomicU64,
    /// Blocks fetched successfully; failures are counted in `fetch_failures`.
    pub blocks_fetched: AtomicU64,
    /// In-flight prefetches that a non-sequential miss had to wait out without them covering the
    /// requested offset (see ensure_cache); the block itself stays cached. High = little
    /// sequential access.
    pub blocks_discarded: AtomicU64,
    /// F4: falhas de fetch
    /// (io::Error do RangeSource) — antes so logadas (log::warn!), nunca contadas.
    pub fetch_failures: AtomicU64,
    /// F4: espelho de PrefetchReader::sequential_streak (campo privado, single-thread na
    /// thread de demux) para leitura externa via bridge/C++ — alto = leitura sequencial
    /// confirmada, 0 = acabou de sofrer um seek nao-sequencial.
    pub sequential_streak: AtomicU32,
    /// F4: espelho de PrefetchReader::is_throttled() (0/1) — throttle termico suspende
    /// read-ahead especulativo (T14.1/T14.2).
    pub throttled: AtomicU32,
    /// Tamanho de bloco alvo dinamico configuravel (ex.: 4MB para 1080p, 12MB para 4K/8K).
    /// Se 0 ou menor que 64KB, o prefetch reader mantem o `block_size` padrao.
    pub target_block_size: AtomicU64,
}

impl PrefetchStats {
    /// Link throughput of the last fetched block in MiB/s, or 0 before the first block.
    pub fn last_block_mibs(&self) -> f32 {
        let us = self.last_fetch_us.load(Ordering::Relaxed);
        if us == 0 {
            return 0.0;
        }
        let bytes = self.last_fetch_bytes.load(Ordering::Relaxed);
        (bytes as f64 / (1024.0 * 1024.0) / (us as f64 / 1_000_000.0)) as f32
    }
}

/// Melhor esforco pra elevar a prioridade da thread de I/O de rede acima do
/// nice padrao (0). Achado desta sessao: nenhuma thread deste workspace
/// definia prioridade/afinidade explicita, e no XR2 Gen 2 (nucleos
/// performance + eficiencia) uma thread nova sem prioridade pode ser
/// escalonada num nucleo de eficiencia — ruim para trabalho CPU-bound (cripto
/// SSH/TLS) que agora roda CONCORRENTEMENTE com o decode, em vez de
/// serializado como antes do read-ahead em background (ver
/// docs/NETWORK-IO-PERFORMANCE.md). Falha silenciosamente (processo sem
/// permissao pra baixar o nice) — so loga o resultado pra confirmar em
/// hardware se a chamada realmente pegou.
fn raise_io_thread_priority() {
    const TARGET_NICE: i32 = -10;
    unsafe {
        let before = libc::getpriority(libc::PRIO_PROCESS, 0);
        libc::setpriority(libc::PRIO_PROCESS, 0, TARGET_NICE);
        let after = libc::getpriority(libc::PRIO_PROCESS, 0);
        // sched_getcpu(): so um snapshot instantaneo (a thread pode migrar
        // depois), mas o suficiente pra confirmar se caiu num nucleo de
        // performance ou eficiencia do XR2 Gen 2 logo apos o setpriority.
        let cpu = libc::sched_getcpu();
        log::info!(
            "vrplayer-prefetch-io: nice {before} -> {after} (pedido {TARGET_NICE}), cpu={cpu}"
        );
    }
}

/// Fonte de bytes por offset absoluto — sem cursor proprio, sem estado de
/// "posicao atual". E o unico contrato que SMB, SFTP, HTTP(S) e FTP
/// precisam implementar; a semantica de `Read`/`Seek` (posicao corrente,
/// EOF, etc.) fica inteira no `PrefetchReader`.
#[allow(clippy::len_without_is_empty)] // "len" aqui e tamanho do arquivo remoto, nao de uma colecao em memoria
pub trait RangeSource: Send {
    /// Le ate `buf.len()` bytes comecando em `offset`. Retorna a quantidade
    /// de bytes efetivamente lidos (pode ser menor que `buf.len()` apenas no
    /// fim do arquivo — 0 significa EOF). Implementacoes devem preencher
    /// `buf` por completo sempre que houver dados suficientes disponiveis —
    /// um "short read" silencioso aqui (retornar menos do que existe, sem
    /// ser EOF) faz o `PrefetchReader` achar que o bloco acabou antes da
    /// hora.
    fn read_range(&mut self, offset: u64, buf: &mut [u8]) -> io::Result<usize>;

    /// Tamanho total em bytes, se conhecido de antemao (SMB/SFTP: retornado
    /// no open; HTTP: Content-Length do probe; FTP: `SIZE`).
    fn len(&self) -> Option<u64>;
}

/// `RangeSource` compartilhavel entre varios `PrefetchReader` sucessivos
/// (ex.: seeks) sem reabrir a conexao — ver `core::demuxer::ConnectionCache`.
/// So serializa acesso via mutex; quem decide reconectar em erro continua
/// sendo a implementacao de `S::read_range` (ex.: `SftpFileSource`).
pub struct SharedRangeSource<S>(Arc<Mutex<S>>);

impl<S> SharedRangeSource<S> {
    pub fn new(inner: Arc<Mutex<S>>) -> Self {
        Self(inner)
    }
}

impl<S: RangeSource> RangeSource for SharedRangeSource<S> {
    fn read_range(&mut self, offset: u64, buf: &mut [u8]) -> io::Result<usize> {
        self.0
            .lock()
            .map_err(|_| io::Error::other("SharedRangeSource: mutex envenenado"))?
            .read_range(offset, buf)
    }

    fn len(&self) -> Option<u64> {
        self.0.lock().ok()?.len()
    }
}

/// 4MB — dentro da faixa 2-8MB que o doc recomenda para o buffer de
/// prefetch (secao 6, "Cuidados e Armadilhas"). O Demuxer usa um valor maior
/// (12MB) para video remoto — ver `core/src/demuxer.rs`.
const DEFAULT_BLOCK_SIZE: usize = 4 * 1024 * 1024;

// 1MB: pequeno o bastante pro primeiro round-trip pos-seek nao travar perceptivelmente.
const DEFAULT_SEEK_BLOCK_SIZE: usize = 1024 * 1024;

// The demuxer alternates between regions that can sit hundreds of MB apart: an MP4 that is not
// interleaved keeps all audio samples together and the video far away from them. With a single
// cached block every audio<->video hop was a synchronous refetch of a block already read moments
// before (~20x traffic amplification measured on an 8K60 SFTP file). Four blocks cover one region
// per stream plus the moov/cues index; at the 12MB playback block size that is <= 48MB resident.
const MAX_CACHED_BLOCKS: usize = 4;

struct Block {
    start: u64,
    data: Vec<u8>,
    len: usize,
}

impl Block {
    fn contains(&self, pos: u64) -> bool {
        self.len > 0 && pos >= self.start && pos < self.start + self.len as u64
    }
}

enum Command {
    Fetch(u64, usize),
    Shutdown,
}

type FetchResult = io::Result<Block>;

/// Fetches one block from `source` and records it in `stats`.
fn fetch_block<S: RangeSource>(
    source: &mut S,
    offset: u64,
    size: usize,
    stats: &PrefetchStats,
) -> FetchResult {
    log::info!("vrplayer-prefetch-io: buscando bloco offset={offset} ({size} bytes)");
    let mut data = vec![0u8; size];
    let fetch_start = std::time::Instant::now();
    let result = source.read_range(offset, &mut data).map(|len| Block {
        start: offset,
        data,
        len,
    });
    match &result {
        Ok(block) => {
            stats
                .bytes_fetched
                .fetch_add(block.len as u64, Ordering::Relaxed);
            stats.blocks_fetched.fetch_add(1, Ordering::Relaxed);
            stats
                .last_fetch_bytes
                .store(block.len as u64, Ordering::Relaxed);
            stats
                .last_fetch_us
                .store(fetch_start.elapsed().as_micros() as u64, Ordering::Relaxed);
        }
        Err(e) => {
            stats.fetch_failures.fetch_add(1, Ordering::Relaxed);
            log::warn!("vrplayer-prefetch-io: falha ao buscar bloco offset={offset}: {e}");
        }
    }
    result
}

enum Fetcher<S> {
    /// A background thread owns the source and fetches the next block while the current one is
    /// consumed.
    Worker {
        cmd_tx: Sender<Command>,
        result_rx: Receiver<FetchResult>,
        worker: Option<JoinHandle<()>>,
    },
    /// No read-ahead: every block is fetched on the reading thread when it is read, so no thread
    /// is spawned for a probe that only reads a header and a frame.
    Inline(S),
}

fn worker_gone_err() -> io::Error {
    log::warn!("PrefetchReader: thread de leitura em background encerrada inesperadamente");
    io::Error::other("PrefetchReader: thread de leitura em background encerrada inesperadamente")
}

pub struct PrefetchReader<S: RangeSource> {
    pos: u64,
    total_len: Option<u64>,
    cache: Vec<u8>,
    cache_start: u64,
    cache_len: usize,
    /// Blocks used before the current one, most recent first; at most `MAX_CACHED_BLOCKS - 1`.
    retained: VecDeque<Block>,
    fetcher: Fetcher<S>,
    /// Offset do bloco cuja busca em background foi disparada e ainda nao
    /// foi consumida — `None` quando nao ha nenhum prefetch em voo (ex.:
    /// acabou de instalar um bloco final/vazio, ver `ensure_cache`).
    pending_start: Option<u64>,
    stats: Arc<PrefetchStats>,
    block_size: usize,
    seek_block_size: usize,
    /// Quantos blocos especulativos seguidos ja foram pedidos desde o
    /// ultimo miss nao-sequencial — ver `next_ramp_size`.
    sequential_streak: u32,
    thermal_throttled: Option<bool>,
    /// `false` desliga a busca especulativa do bloco seguinte (ver `without_read_ahead`).
    read_ahead: bool,
}

impl<S: RangeSource + 'static> PrefetchReader<S> {
    pub fn new(source: S) -> Self {
        Self::with_block_size(source, DEFAULT_BLOCK_SIZE)
    }

    pub fn with_block_size(source: S, block_size: usize) -> Self {
        let block_size = block_size.max(64 * 1024);
        Self::with_block_sizes(source, block_size, block_size.min(DEFAULT_SEEK_BLOCK_SIZE))
    }

    /// Leitor sem read-ahead, para acessos curtos e pontuais (miniatura, metadados) em que o bloco
    /// seguinte quase nunca chega a ser lido: cada bloco, de `block_size` bytes (tambem no primeiro
    /// e apos um seek), so e buscado quando alguem le dentro dele, na propria thread que le (sem
    /// thread de background). Playback continua usando `with_block_sizes`.
    pub fn without_read_ahead(source: S, block_size: usize) -> Self {
        let block_size = block_size.max(64 * 1024);
        Self::assemble(
            source.len(),
            Fetcher::Inline(source),
            Arc::new(PrefetchStats::default()),
            block_size,
            block_size,
            false,
        )
    }

    fn assemble(
        total_len: Option<u64>,
        fetcher: Fetcher<S>,
        stats: Arc<PrefetchStats>,
        block_size: usize,
        seek_block_size: usize,
        read_ahead: bool,
    ) -> Self {
        Self {
            pos: 0,
            total_len,
            cache: Vec::new(),
            cache_start: 0,
            cache_len: 0,
            retained: VecDeque::new(),
            fetcher,
            pending_start: None,
            stats,
            block_size,
            seek_block_size,
            sequential_streak: 0,
            thermal_throttled: None,
            read_ahead,
        }
    }

    /// Como `with_block_size`, mas com o tamanho do bloco pos-seek explicito.
    pub fn with_block_sizes(mut source: S, block_size: usize, seek_block_size: usize) -> Self {
        let block_size = block_size.max(64 * 1024);
        let seek_block_size = seek_block_size.max(64 * 1024).min(block_size);
        let total_len = source.len();

        let (cmd_tx, cmd_rx) = mpsc::channel::<Command>();
        let (result_tx, result_rx) = mpsc::channel::<FetchResult>();
        let stats = Arc::new(PrefetchStats::default());
        let worker_stats = stats.clone();

        let worker = std::thread::Builder::new()
            .name("vrplayer-prefetch-io".to_string())
            .spawn(move || {
                raise_io_thread_priority();
                for cmd in cmd_rx {
                    match cmd {
                        Command::Fetch(offset, size) => {
                            // Vec novo por bloco (nao reaproveita o buffer da
                            // thread principal): os dados precisam atravessar
                            // o canal por valor. Blocos sao grandes mas raros
                            // (segundos de video cada), entao a alocacao nao
                            // e o gargalo aqui.
                            let result = fetch_block(&mut source, offset, size, &worker_stats);
                            if result_tx.send(result).is_err() {
                                break;
                            }
                        }
                        Command::Shutdown => break,
                    }
                }
                // `source` (conexao SMB/SFTP/HTTP/FTP) e fechada aqui via Drop.
            })
            .expect("falha ao criar thread de prefetch em background");

        let fetcher = Fetcher::Worker {
            cmd_tx,
            result_rx,
            worker: Some(worker),
        };
        let mut this = Self::assemble(total_len, fetcher, stats, block_size, seek_block_size, true);
        // Dispara a busca do primeiro bloco ja na construcao: o primeiro
        // `read()` (quase sempre offset 0) encontra o prefetch em andamento
        // em vez de comecar do zero. Tamanho pequeno (nao block_size): abrir
        // um arquivo novo e tao "cold start" quanto um seek — probe do
        // demuxer nao deveria pagar o mesmo round-trip grande que a leitura
        // sequencial em regime permanente.
        this.kick_prefetch_sized(0, seek_block_size);
        this
    }

    /// Permite forçar localmente o estado de thermal throttle neste reader
    /// (útil para testes unitários isolados de concorrência).
    pub fn set_local_thermal_throttle(&mut self, active: bool) {
        self.thermal_throttled = Some(active);
    }

    fn is_throttled(&self) -> bool {
        let throttled = self
            .thermal_throttled
            .unwrap_or_else(is_thermal_throttle_active);
        // F4: espelha pra leitura externa (bridge/C++) — ver PrefetchStats::throttled.
        self.stats
            .throttled
            .store(throttled as u32, Ordering::Relaxed);
        throttled
    }

    fn cache_hit(&self, pos: u64) -> bool {
        self.cache_len > 0
            && pos >= self.cache_start
            && pos < self.cache_start + self.cache_len as u64
    }

    /// Clone do `Arc` de instrumentacao — pega isto ANTES de entregar o
    /// `PrefetchReader` para o `StreamIo` do FFmpeg (que o engole por
    /// dentro de um `Box<dyn Read+Seek+Send>` opaco); ver
    /// `core::demuxer::Demuxer::network_stats`.
    pub fn stats(&self) -> Arc<PrefetchStats> {
        self.stats.clone()
    }

    /// Dispara em background a busca do bloco iniciando em `offset`, se
    /// ainda fizer sentido (dentro do tamanho conhecido do arquivo). Nao
    /// bloqueia — o resultado chega por `result_rx` numa chamada futura.
    /// Tamanho em rampa (ver `next_ramp_size`): o primeiro bloco especulativo
    /// apos um seek nao pula direto pro `block_size` cheio — a leitura
    /// sequencial confirmada uma vez ja e um sinal razoavel, mas ainda nao
    /// forte o bastante pra pagar o bloco inteiro se o acesso for so um
    /// pulo curto (ex.: keyframe seguinte de um GOP menor que o esperado).
    fn kick_prefetch(&mut self, offset: u64) {
        if !self.read_ahead {
            return;
        }
        if self.is_throttled() {
            // T14.1/T14.2: Em estresse térmico, suspende read-ahead especulativo
            return;
        }
        let size = self.next_ramp_size();
        self.kick_prefetch_sized(offset, size);
    }

    fn next_ramp_size(&mut self) -> usize {
        let target = self.stats.target_block_size.load(Ordering::Relaxed) as usize;
        let effective_block_size = if target >= 64 * 1024 {
            target
        } else {
            self.block_size
        };
        let size = if self.sequential_streak == 0 {
            (self.seek_block_size * 4).min(effective_block_size)
        } else {
            effective_block_size
        };
        self.sequential_streak = self.sequential_streak.saturating_add(1);
        // F4: espelha pra leitura externa (bridge/C++) — ver PrefetchStats::sequential_streak.
        self.stats
            .sequential_streak
            .store(self.sequential_streak, Ordering::Relaxed);
        size
    }

    fn kick_prefetch_sized(&mut self, offset: u64, size: usize) {
        if let Some(total) = self.total_len
            && offset >= total
        {
            return;
        }
        if let Fetcher::Worker { cmd_tx, .. } = &self.fetcher
            && cmd_tx.send(Command::Fetch(offset, size)).is_ok()
        {
            self.pending_start = Some(offset);
        }
    }

    /// The block of the prefetch in flight (`pending_start`); only a worker ever has one.
    fn recv_pending(&self) -> io::Result<FetchResult> {
        match &self.fetcher {
            Fetcher::Worker { result_rx, .. } => result_rx.recv().map_err(|_| worker_gone_err()),
            Fetcher::Inline(_) => Err(worker_gone_err()),
        }
    }

    /// Fetches the block at `offset` and waits for it.
    fn fetch_now(&mut self, offset: u64, size: usize) -> io::Result<FetchResult> {
        match &mut self.fetcher {
            Fetcher::Worker {
                cmd_tx, result_rx, ..
            } => {
                cmd_tx
                    .send(Command::Fetch(offset, size))
                    .map_err(|_| worker_gone_err())?;
                result_rx.recv().map_err(|_| worker_gone_err())
            }
            Fetcher::Inline(source) => Ok(fetch_block(source, offset, size, &self.stats)),
        }
    }

    fn install(&mut self, block: Block) {
        let previous = Block {
            start: self.cache_start,
            data: std::mem::replace(&mut self.cache, block.data),
            len: self.cache_len,
        };
        self.cache_start = block.start;
        self.cache_len = block.len;
        if previous.len > 0 {
            self.retained.push_front(previous);
            self.retained.truncate(MAX_CACHED_BLOCKS - 1);
        }
    }

    fn activate_retained(&mut self, pos: u64) -> bool {
        let Some(index) = self.retained.iter().position(|b| b.contains(pos)) else {
            return false;
        };
        if let Some(block) = self.retained.remove(index) {
            self.install(block);
        }
        true
    }

    /// Garante que o bloco contendo `pos` esta em `self.cache`, buscando-o
    /// (sincronamente, se necessario) ou reaproveitando um prefetch em
    /// background ja em voo.
    fn ensure_cache(&mut self, pos: u64) -> io::Result<()> {
        if self.cache_hit(pos) {
            // Ja dentro do bloco corrente. Se ele veio de um miss
            // NAO-sequencial (seek) sem prefetch especulativo ainda em voo,
            // este e o primeiro acesso que confirma que a leitura continua
            // dentro dele — so agora vale disparar o proximo bloco (ver doc
            // do modulo sobre por que isso nao acontece direto no install).
            if self.pending_start.is_none() && self.cache_len > 0 {
                self.kick_prefetch(self.cache_start + self.cache_len as u64);
            }
            return Ok(());
        }

        // Jumping back to a region read moments ago (the other stream of a non-interleaved file)
        // must neither refetch it nor cancel the read-ahead in flight for the region it left.
        if self.activate_retained(pos) {
            return Ok(());
        }

        if self.pending_start == Some(pos) {
            // Caminho feliz: leitura sequencial alcancou exatamente o bloco
            // que o prefetch anterior ja comecou a buscar.
            let result = self.recv_pending()?;
            self.pending_start = None;
            self.install(result?);
            if self.cache_len > 0 {
                // Ainda sequencial — encadeia o proximo prefetch normalmente.
                self.kick_prefetch(self.cache_start + self.cache_len as u64);
            }
        } else {
            // Cache-miss que nao bate com o prefetch em andamento — ou e a
            // primeiríssima leitura, ou um seek de verdade tornou o
            // prefetch em voo obsoleto. O worker processa um Command por
            // vez; se havia um pedido pendente, drena a resposta (descartada)
            // antes de pedir o bloco certo, para nao deixar uma resposta
            // orfa no canal.
            if self.pending_start.take().is_some() {
                // The block already crossed the network; keep it, since a jump back to the region
                // it continues is likely. A failed fetch is dropped: the sync fetch below retries.
                let pending = self.recv_pending()?;
                if let Ok(block) = pending {
                    let covers_pos = block.contains(pos);
                    self.install(block);
                    if covers_pos {
                        self.kick_prefetch(self.cache_start + self.cache_len as u64);
                        return Ok(());
                    }
                }
                self.stats.blocks_discarded.fetch_add(1, Ordering::Relaxed);
            }
            self.sequential_streak = 0;
            self.stats.sequential_streak.store(0, Ordering::Relaxed);
            let result = self.fetch_now(pos, self.seek_block_size)?;
            self.install(result?);
            // Deliberadamente NAO kicka o proximo bloco aqui — ver doc do
            // modulo e o comentario no ramo cache_hit acima.
        }
        Ok(())
    }
}

impl<S: RangeSource + 'static> Read for PrefetchReader<S> {
    fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
        if buf.is_empty() {
            return Ok(0);
        }
        if let Some(total) = self.total_len
            && self.pos >= total
        {
            return Ok(0); // EOF
        }
        self.ensure_cache(self.pos)?;
        if self.cache_len == 0 {
            return Ok(0); // fonte esgotada de verdade
        }
        let offset_in_cache = (self.pos - self.cache_start) as usize;
        let available = self.cache_len - offset_in_cache;
        let n = available.min(buf.len());
        buf[..n].copy_from_slice(&self.cache[offset_in_cache..offset_in_cache + n]);
        self.pos += n as u64;
        Ok(n)
    }
}

impl<S: RangeSource + 'static> Seek for PrefetchReader<S> {
    fn seek(&mut self, pos: SeekFrom) -> io::Result<u64> {
        let new_pos: i64 = match pos {
            SeekFrom::Start(p) => p as i64,
            SeekFrom::Current(d) => self.pos as i64 + d,
            SeekFrom::End(d) => {
                let len = self.total_len.ok_or_else(|| {
                    io::Error::new(
                        io::ErrorKind::Unsupported,
                        "tamanho desconhecido: SeekFrom::End nao suportado nesta fonte",
                    )
                })?;
                len as i64 + d
            }
        };
        if new_pos < 0 {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                "seek para posicao negativa",
            ));
        }
        self.pos = new_pos as u64;
        Ok(self.pos)
    }
}

impl<S: RangeSource> Drop for PrefetchReader<S> {
    fn drop(&mut self) {
        // Se o worker ja caiu sozinho (canal fechado), nao ha nada a
        // reportar — so tenta dar join mesmo assim.
        if let Fetcher::Worker { cmd_tx, worker, .. } = &mut self.fetcher {
            let _ = cmd_tx.send(Command::Shutdown);
            if let Some(handle) = worker.take() {
                let _ = handle.join();
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::atomic::{AtomicUsize, Ordering};
    use std::sync::{Arc, Condvar, mpsc as std_mpsc};
    use std::time::{Duration, Instant};

    /// Fonte fake em memoria com atraso artificial configuravel por chamada
    /// e um contador de leituras compartilhado. A fonte real e movida para
    /// dentro da thread de background do `PrefetchReader`, entao os testes
    /// precisam de um handle externo (`Arc<AtomicUsize>`) para continuar
    /// observando quantas leituras aconteceram depois que o reader existe.
    struct DelayedMemSource {
        data: Vec<u8>,
        delay: Duration,
        reads: Arc<AtomicUsize>,
        fail_at: Option<u64>,
    }

    impl RangeSource for DelayedMemSource {
        fn read_range(&mut self, offset: u64, buf: &mut [u8]) -> io::Result<usize> {
            self.reads.fetch_add(1, Ordering::SeqCst);
            if Some(offset) == self.fail_at {
                return Err(io::Error::other("falha simulada de rede"));
            }
            if !self.delay.is_zero() {
                std::thread::sleep(self.delay);
            }
            let offset = offset as usize;
            if offset >= self.data.len() {
                return Ok(0);
            }
            let n = (self.data.len() - offset).min(buf.len());
            buf[..n].copy_from_slice(&self.data[offset..offset + n]);
            Ok(n)
        }

        fn len(&self) -> Option<u64> {
            Some(self.data.len() as u64)
        }
    }

    fn instant_source(data: Vec<u8>, fail_at: Option<u64>) -> (DelayedMemSource, Arc<AtomicUsize>) {
        let reads = Arc::new(AtomicUsize::new(0));
        (
            DelayedMemSource {
                data,
                delay: Duration::ZERO,
                reads: reads.clone(),
                fail_at,
            },
            reads,
        )
    }

    // #199: the panel needs the link throughput of a block, not bytes counted only when a block completes.
    #[test]
    fn stats_report_the_size_and_throughput_of_the_last_fetched_block() {
        let block = 1024 * 1024;
        let source = DelayedMemSource {
            data: vec![7u8; block],
            delay: Duration::from_millis(20),
            reads: Arc::new(AtomicUsize::new(0)),
            fail_at: None,
        };
        let mut reader = PrefetchReader::without_read_ahead(source, block);
        reader.read_exact(&mut [0u8; 1024]).unwrap();

        let stats = reader.stats();
        assert_eq!(stats.last_fetch_bytes.load(Ordering::Relaxed), block as u64);
        assert!(stats.last_fetch_us.load(Ordering::Relaxed) >= 20_000);
        let mibs = stats.last_block_mibs();
        assert!(
            mibs > 0.0 && mibs <= 50.0,
            "1 MiB in >= 20 ms is at most 50 MiB/s, got {mibs}"
        );
    }

    #[test]
    fn last_block_mibs_is_zero_before_any_block_arrives() {
        assert_eq!(PrefetchStats::default().last_block_mibs(), 0.0);
    }

    #[test]
    fn sequential_reads_hit_one_block_per_prefetch() {
        let data: Vec<u8> = (0..255u8).cycle().take(10_000).collect();
        let (source, reads) = instant_source(data.clone(), None);
        let mut reader = PrefetchReader::with_block_size(source, 4096);

        let mut out = vec![0u8; data.len()];
        let mut total = 0;
        while total < out.len() {
            let n = reader.read(&mut out[total..]).unwrap();
            if n == 0 {
                break;
            }
            total += n;
        }
        assert_eq!(out, data);
        // 10_000 bytes / 4096-byte blocks = 3 buscas (0, 4096, 8192), bem
        // menos que 10_000 reads individuais.
        assert!(
            reads.load(Ordering::SeqCst) <= 4,
            "leituras de rede: {}",
            reads.load(Ordering::SeqCst)
        );
    }

    #[test]
    fn seek_and_read() {
        let data: Vec<u8> = (0..255u8).cycle().take(10_000).collect();
        let (source, _reads) = instant_source(data.clone(), None);
        let mut reader = PrefetchReader::with_block_size(source, 4096);

        reader.seek(SeekFrom::Start(9000)).unwrap();
        let mut out = [0u8; 500];
        let n = reader.read(&mut out).unwrap();
        assert_eq!(n, 500);
        assert_eq!(&out[..], &data[9000..9500]);
    }

    /// Prova a razao de existir do redesenho: com read-ahead em background,
    /// o tempo total para ler N blocos com um consumidor lento fica muito
    /// abaixo de N * (delay_de_rede + tempo_de_consumo) — o delay do
    /// PROXIMO bloco e pago em paralelo enquanto o bloco ATUAL e consumido,
    /// em vez de em serie.
    #[test]
    fn background_prefetch_overlaps_network_delay_with_consumption() {
        let block = 64 * 1024;
        let n_blocks = 4;
        let delay = Duration::from_millis(60);
        let consume_delay = Duration::from_millis(60);
        let data: Vec<u8> = (0..255u8).cycle().take(block * n_blocks).collect();
        let reads = Arc::new(AtomicUsize::new(0));
        let source = DelayedMemSource {
            data: data.clone(),
            delay,
            reads: reads.clone(),
            fail_at: None,
        };
        let mut reader = PrefetchReader::with_block_size(source, block);

        let mut out = vec![0u8; data.len()];
        let start = Instant::now();
        let mut done = 0;
        while done < out.len() {
            let end = (done + block).min(out.len());
            let n = reader.read(&mut out[done..end]).unwrap();
            assert!(n > 0);
            done += n;
            std::thread::sleep(consume_delay); // simula o decoder consumindo o bloco
        }
        let elapsed = start.elapsed();

        assert_eq!(out, data);
        let without_overlap = (delay + consume_delay) * n_blocks as u32;
        assert!(
            elapsed < without_overlap - delay,
            "prefetch nao sobrepos rede e consumo: elapsed={elapsed:?} sem-overlap-estimado={without_overlap:?}"
        );
    }

    /// Um seek para longe enquanto um prefetch sequencial ainda esta em voo
    /// nao pode corromper a proxima leitura nem travar — o resultado obsoleto
    /// e apenas descartado (ver `ensure_cache`).
    #[test]
    fn seek_during_pending_prefetch_returns_correct_data() {
        let block = 4096;
        let data: Vec<u8> = (0..255u8).cycle().take(block * 5).collect();
        let source = DelayedMemSource {
            data: data.clone(),
            delay: Duration::from_millis(20),
            reads: Arc::new(AtomicUsize::new(0)),
            fail_at: None,
        };
        let mut reader = PrefetchReader::with_block_size(source, block);

        // Consome o bloco 0 — dispara o prefetch do bloco 1 em background.
        let mut first = vec![0u8; block];
        reader.read_exact(&mut first).unwrap();
        assert_eq!(first, data[..block]);

        // Sem esperar o prefetch do bloco 1, pula bem mais longe: o
        // prefetch em voo fica obsoleto.
        let jump_to = (block * 4) as u64;
        reader.seek(SeekFrom::Start(jump_to)).unwrap();
        let mut tail = vec![0u8; block];
        reader.read_exact(&mut tail).unwrap();
        assert_eq!(tail, data[jump_to as usize..jump_to as usize + block]);

        // E volta para o meio do arquivo normalmente depois.
        reader.seek(SeekFrom::Start(block as u64)).unwrap();
        let mut middle = vec![0u8; block];
        reader.read_exact(&mut middle).unwrap();
        assert_eq!(middle, data[block..block * 2]);
    }

    /// Padrao misto de acesso sequencial e aleatorio comparado byte a byte
    /// contra o buffer de referencia — pega qualquer corrupcao sutil de
    /// offset introduzida pelo estado de prefetch (`pending_start`,
    /// instalacao de bloco) sob varios seeks em sequencia.
    #[test]
    fn mixed_sequential_and_random_access_matches_reference() {
        let block = 1024;
        let data: Vec<u8> = (0..255u8).cycle().take(block * 10).collect();
        let (source, _reads) = instant_source(data.clone(), None);
        let mut reader = PrefetchReader::with_block_size(source, block);

        let plan: &[(u64, usize)] = &[
            (0, 500),
            (500, 1200),
            (9500, 300),
            (0, 100),
            (3000, 2500),
            (10240 - 50, 50),
        ];
        for &(offset, len) in plan {
            reader.seek(SeekFrom::Start(offset)).unwrap();
            let mut buf = vec![0u8; len];
            reader.read_exact(&mut buf).unwrap();
            assert_eq!(
                buf,
                data[offset as usize..offset as usize + len],
                "mismatch lendo offset={offset} len={len}"
            );
        }
    }

    /// `Drop` deve mandar `Shutdown` e dar `join` na thread de background
    /// sincronamente — sem isso a conexao de rede (dentro do worker) so
    /// fecharia quando o SO decidisse, e um teste seguinte poderia rodar com
    /// a thread anterior ainda viva. Roda o `drop` numa thread separada com
    /// timeout para o proprio teste nao travar a suite inteira se houver
    /// regressao de deadlock.
    #[test]
    fn drop_joins_background_thread_without_hanging() {
        let block = 4096;
        let data: Vec<u8> = (0..255u8).cycle().take(block * 3).collect();
        let (source, _reads) = instant_source(data, None);
        let mut reader = PrefetchReader::with_block_size(source, block);

        let mut buf = vec![0u8; block];
        reader.read_exact(&mut buf).unwrap(); // deixa um prefetch do proximo bloco em voo

        let (done_tx, done_rx) = std_mpsc::channel();
        std::thread::spawn(move || {
            drop(reader);
            let _ = done_tx.send(());
        });
        done_rx
            .recv_timeout(Duration::from_secs(2))
            .expect("drop do PrefetchReader nao encerrou a thread de background a tempo");
    }

    /// Erro da fonte (falha de rede simulada) deve propagar como `Err` para
    /// quem chamou `read`, nao travar nem ser engolido silenciosamente.
    #[test]
    fn source_error_propagates_to_read_caller() {
        let block = 4096;
        let data: Vec<u8> = (0..255u8).cycle().take(block * 2).collect();
        let (source, _reads) = instant_source(data, Some(0));
        let mut reader = PrefetchReader::with_block_size(source, block);

        let mut buf = vec![0u8; block];
        let result = reader.read(&mut buf);
        assert!(
            result.is_err(),
            "erro da fonte deveria propagar, obteve: {result:?}"
        );
    }

    /// Fonte fake que registra o TAMANHO de cada `read_range` pedido, para
    /// provar a rampa (T-seek-ux): o primeiro fetch pos-seek deve ser
    /// pequeno, os seguintes (leitura sequencial confirmada) devem voltar ao
    /// tamanho cheio. Sincronizada via `Condvar` para testes determinísticos sem `thread::sleep`.
    type SizeSyncPair = Arc<(Mutex<Vec<usize>>, Condvar)>;

    struct SizeTrackingSource {
        data: Vec<u8>,
        requested_sizes: SizeSyncPair,
    }

    impl SizeTrackingSource {
        fn new(data: Vec<u8>) -> (Self, SizeSyncPair) {
            let pair = Arc::new((Mutex::new(Vec::new()), Condvar::new()));
            (
                Self {
                    data,
                    requested_sizes: pair.clone(),
                },
                pair,
            )
        }
    }

    impl RangeSource for SizeTrackingSource {
        fn read_range(&mut self, offset: u64, buf: &mut [u8]) -> io::Result<usize> {
            {
                let (lock, cvar) = &*self.requested_sizes;
                let mut sizes = lock.lock().unwrap();
                sizes.push(buf.len());
                cvar.notify_all();
            }
            let offset = offset as usize;
            if offset >= self.data.len() {
                return Ok(0);
            }
            let n = (self.data.len() - offset).min(buf.len());
            buf[..n].copy_from_slice(&self.data[offset..offset + n]);
            Ok(n)
        }

        fn len(&self) -> Option<u64> {
            Some(self.data.len() as u64)
        }
    }

    fn wait_for_requests(pair: &Arc<(Mutex<Vec<usize>>, Condvar)>, min_count: usize) -> Vec<usize> {
        let (lock, cvar) = &**pair;
        let mut sizes = lock.lock().unwrap();
        let deadline = std::time::Instant::now() + Duration::from_secs(2);
        while sizes.len() < min_count {
            let now = std::time::Instant::now();
            if now >= deadline {
                break;
            }
            let (guard, _) = cvar.wait_timeout(sizes, deadline - now).unwrap();
            sizes = guard;
        }
        sizes.clone()
    }

    #[test]
    fn fresh_open_fetches_small_first_block_instead_of_full_size() {
        let full_block = 8 * 1024 * 1024;
        let seek_block = 512 * 1024;
        let data: Vec<u8> = (0..255u8).cycle().take(full_block * 3).collect();
        let (source, sizes) = SizeTrackingSource::new(data.clone());
        let mut reader = PrefetchReader::with_block_sizes(source, full_block, seek_block);

        let mut buf = vec![0u8; 100];
        reader.read_exact(&mut buf).unwrap();
        assert_eq!(buf, data[..100]);

        let requested = wait_for_requests(&sizes, 1);
        assert_eq!(
            requested.first(),
            Some(&seek_block),
            "esperava o primeiro fetch (construcao) ser de {seek_block} bytes, fetches pedidos: {requested:?}"
        );
    }

    #[test]
    fn seek_fetches_small_block_instead_of_full_size() {
        let full_block = 8 * 1024 * 1024;
        let seek_block = 512 * 1024;
        let data: Vec<u8> = (0..255u8).cycle().take(full_block * 3).collect();
        let (source, sizes) = SizeTrackingSource::new(data.clone());
        let mut reader = PrefetchReader::with_block_sizes(source, full_block, seek_block);

        let jump_to = (full_block * 2) as u64;
        reader.seek(SeekFrom::Start(jump_to)).unwrap();
        let mut buf = vec![0u8; 100];
        reader.read_exact(&mut buf).unwrap();
        assert_eq!(buf, data[jump_to as usize..jump_to as usize + 100]);

        // O ultimo fetch e o que respondeu a leitura pos-seek.
        let requested = wait_for_requests(&sizes, 2);
        assert_eq!(
            requested.last(),
            Some(&seek_block),
            "esperava o fetch pos-seek ser de {seek_block} bytes, fetches pedidos: {requested:?}"
        );
    }

    #[test]
    fn sequential_reads_after_seek_ramp_back_to_full_block_size() {
        let full_block = 4 * 1024 * 1024;
        let seek_block = 256 * 1024;
        let medium_block = (seek_block * 4).min(full_block);
        let data: Vec<u8> = (0..255u8).cycle().take(full_block * 4).collect();
        let (source, sizes) = SizeTrackingSource::new(data.clone());
        let mut reader = PrefetchReader::with_block_sizes(source, full_block, seek_block);

        let jump_to = (full_block * 2) as u64;
        reader.seek(SeekFrom::Start(jump_to)).unwrap();
        // Lê através do bloco pós-seek e do bloco médio intermediário,
        // confirmando continuidade sequencial para que a rampa alcance
        // o prefetch de tamanho cheio (full_block).
        let mut out = vec![0u8; seek_block + medium_block + 4096];
        let mut done = 0;
        while done < out.len() {
            let chunk = 4096.min(out.len() - done);
            reader.read_exact(&mut out[done..done + chunk]).unwrap();
            done += chunk;
        }
        assert_eq!(out, data[jump_to as usize..jump_to as usize + out.len()]);

        // Aguarda determinísticamente o prefetch especulativo do bloco cheio.
        let requested = wait_for_requests(&sizes, 4);
        assert!(
            requested.contains(&full_block),
            "esperava a rampa voltar ao bloco cheio ({full_block}) apos leitura sequencial, fetches pedidos: {requested:?}"
        );
    }

    #[test]
    fn ramp_grows_in_three_steps_seek_then_medium_then_full() {
        let full_block = 8 * 1024 * 1024;
        let seek_block = 512 * 1024;
        let medium_block = (seek_block * 4).min(full_block);
        let data: Vec<u8> = (0..255u8).cycle().take(full_block * 4).collect();
        let (source, sizes) = SizeTrackingSource::new(data.clone());
        let mut reader = PrefetchReader::with_block_sizes(source, full_block, seek_block);

        let jump_to = (full_block * 2) as u64;
        reader.seek(SeekFrom::Start(jump_to)).unwrap();
        // Fica dentro do bloco medio (nao cruza pro cheio): consumir o bloco
        // cheio instalado dispararia mais um kick especulativo encadeado,
        // o que tornaria a asserção de 3 passos exatos fragil.
        let mut out = vec![0u8; seek_block + medium_block - 4096];
        let mut done = 0;
        while done < out.len() {
            let chunk = 4096.min(out.len() - done);
            reader.read_exact(&mut out[done..done + chunk]).unwrap();
            done += chunk;
        }
        assert_eq!(out, data[jump_to as usize..jump_to as usize + out.len()]);

        // Aguarda determinísticamente os 4 passos totais (construção + rampa de 3 passos)
        let requested = wait_for_requests(&sizes, 4);
        // `ends_with` (nao `==`): a construcao ja dispara um kick(0, seek_block)
        // proprio antes do seek acontecer, que tambem aparece na lista.
        assert!(
            requested.ends_with(&[seek_block, medium_block, full_block]),
            "esperava a rampa em 3 passos (seek -> medio -> cheio) no final, fetches pedidos: {requested:?}"
        );
    }

    #[test]
    fn thermal_throttle_pauses_speculative_prefetch() {
        let block_size = 64 * 1024;
        let data: Vec<u8> = (0..255u8).cycle().take(block_size * 4).collect();
        let (source, sizes) = SizeTrackingSource::new(data.clone());
        let mut reader = PrefetchReader::with_block_size(source, block_size);
        reader.set_local_thermal_throttle(true);

        // O bloco inicial (0) é buscado na criação via kick_prefetch_sized
        let requested = wait_for_requests(&sizes, 1);
        assert_eq!(requested.len(), 1);

        // Consome todo o bloco 0 sequencialmente
        let mut out = vec![0u8; block_size];
        reader.read_exact(&mut out).unwrap();
        assert_eq!(out, data[0..block_size]);

        // Com thermal throttle ativo, aguarda breve janela confirmando que nenhum novo prefetch ocorre
        let (lock, cvar) = &*sizes;
        let guard = lock.lock().unwrap();
        let (guard_after, _) = cvar.wait_timeout(guard, Duration::from_millis(30)).unwrap();
        assert_eq!(
            guard_after.len(),
            1,
            "com thermal throttle ativo, nenhum prefetch especulativo deveria ter sido disparado: {:?}",
            *guard_after
        );
    }

    /// Fonte que simula entrega parcial de blocos (ex.: quando ocorre timeout de
    /// rede / stall e a fonte entrega apenas o que conseguiu antes ou depois da retomada).
    /// O PrefetchReader deve continuar lendo o fluxo completo sem perdas ou offsets desalinhados.
    struct PartialDeliverySource {
        data: Vec<u8>,
        max_chunk: usize,
    }

    impl RangeSource for PartialDeliverySource {
        fn read_range(&mut self, offset: u64, buf: &mut [u8]) -> io::Result<usize> {
            let offset = offset as usize;
            if offset >= self.data.len() {
                return Ok(0);
            }
            let n = (self.data.len() - offset)
                .min(buf.len())
                .min(self.max_chunk);
            buf[..n].copy_from_slice(&self.data[offset..offset + n]);
            Ok(n)
        }

        fn len(&self) -> Option<u64> {
            Some(self.data.len() as u64)
        }
    }

    #[test]
    fn partial_block_delivery_handled_correctly() {
        let block_size = 4096;
        let data: Vec<u8> = (0..255u8).cycle().take(block_size * 5).collect();
        // Força cada read_range a entregar no máximo 1000 bytes (< block_size)
        let source = PartialDeliverySource {
            data: data.clone(),
            max_chunk: 1000,
        };
        let mut reader = PrefetchReader::with_block_size(source, block_size);

        let mut out = vec![0u8; data.len()];
        reader
            .read_exact(&mut out)
            .expect("falha ao ler de fonte com entrega parcial");
        assert_eq!(
            out, data,
            "dados lidos diferem do conteudo original sob entregas parciais"
        );
    }

    #[test]
    fn dynamic_target_block_size_overrides_default_block_size() {
        let full_block = 12 * 1024 * 1024;
        let seek_block = 512 * 1024;
        let target_override = 4 * 1024 * 1024;
        let data: Vec<u8> = (0..255u8).cycle().take(full_block * 3).collect();
        let (source, sizes) = SizeTrackingSource::new(data.clone());
        let mut reader = PrefetchReader::with_block_sizes(source, full_block, seek_block);

        // Configura target_block_size dinamicamente
        reader
            .stats()
            .target_block_size
            .store(target_override as u64, Ordering::Relaxed);

        let jump_to = full_block as u64;
        reader.seek(SeekFrom::Start(jump_to)).unwrap();
        // Consome bloco do seek + bloco intermediario
        let medium_block = (seek_block * 4).min(target_override);
        let mut out = vec![0u8; seek_block + medium_block + 4096];
        let mut done = 0;
        while done < out.len() {
            let chunk = 4096.min(out.len() - done);
            reader.read_exact(&mut out[done..done + chunk]).unwrap();
            done += chunk;
        }

        let requested = wait_for_requests(&sizes, 4);
        assert!(
            requested.contains(&target_override),
            "esperava fetch respeitar target_block_size ({target_override}), fetches: {requested:?}"
        );
        assert!(
            !requested.contains(&full_block),
            "bloco default original ({full_block}) nao deveria ter sido requisitado apos override, fetches: {requested:?}"
        );
    }

    struct ThreadRecordingSource {
        data: Vec<u8>,
        threads: Arc<Mutex<Vec<std::thread::ThreadId>>>,
    }

    impl RangeSource for ThreadRecordingSource {
        fn read_range(&mut self, offset: u64, buf: &mut [u8]) -> io::Result<usize> {
            self.threads
                .lock()
                .unwrap()
                .push(std::thread::current().id());
            let start = (offset as usize).min(self.data.len());
            let n = buf.len().min(self.data.len() - start);
            buf[..n].copy_from_slice(&self.data[start..start + n]);
            Ok(n)
        }

        fn len(&self) -> Option<u64> {
            Some(self.data.len() as u64)
        }
    }

    // Every thumbnail and metadata probe built one of these: a worker thread per probe, for a
    // reader that never fetches ahead and so never has anything to overlap.
    #[test]
    fn without_read_ahead_spawns_no_worker_and_reads_on_the_calling_thread() {
        let data: Vec<u8> = (0..251u8).cycle().take(600_000).collect();
        let threads = Arc::new(Mutex::new(Vec::new()));
        let source = ThreadRecordingSource {
            data: data.clone(),
            threads: threads.clone(),
        };
        let mut reader = PrefetchReader::without_read_ahead(source, 100_000);
        assert!(matches!(reader.fetcher, Fetcher::Inline(_)));

        let mut all = Vec::new();
        reader.read_to_end(&mut all).unwrap();
        reader.seek(SeekFrom::Start(250_000)).unwrap();
        let mut out = [0u8; 1000];
        reader.read_exact(&mut out).unwrap();

        assert_eq!(all, data);
        assert_eq!(&out[..], &data[250_000..251_000]);
        let caller = std::thread::current().id();
        let threads = threads.lock().unwrap();
        assert!(!threads.is_empty());
        assert!(threads.iter().all(|&t| t == caller));
    }

    #[test]
    fn the_read_ahead_reader_still_fetches_on_its_worker() {
        let threads = Arc::new(Mutex::new(Vec::new()));
        let source = ThreadRecordingSource {
            data: vec![7u8; 300_000],
            threads: threads.clone(),
        };
        let mut reader = PrefetchReader::with_block_size(source, 100_000);
        reader.read_exact(&mut [0u8; 10]).unwrap();
        let caller = std::thread::current().id();
        assert!(threads.lock().unwrap().iter().all(|&t| t != caller));
    }

    /// Acessos pontuais (miniatura, metadados) nao podem pagar por um bloco seguinte que ninguem le:
    /// com o padrao, o primeiro acerto dispara o proximo bloco; sem read-ahead, so o que foi lido e buscado.
    #[test]
    fn without_read_ahead_never_fetches_a_block_nobody_read() {
        let data: Vec<u8> = (0..255u8).cycle().take(1024 * 1024).collect();
        let block = 128 * 1024;

        let (source, reads) = instant_source(data.clone(), None);
        let mut speculative = PrefetchReader::with_block_sizes(source, block, 64 * 1024);
        speculative.read_exact(&mut [0u8; 1024]).unwrap();
        let deadline = Instant::now() + Duration::from_secs(2);
        while reads.load(Ordering::SeqCst) < 2 && Instant::now() < deadline {
            std::thread::sleep(Duration::from_millis(5));
        }
        assert!(
            reads.load(Ordering::SeqCst) >= 2,
            "premissa do teste: o leitor padrao busca o bloco seguinte sozinho"
        );

        let (source, reads) = instant_source(data, None);
        let mut lean = PrefetchReader::without_read_ahead(source, block);
        lean.read_exact(&mut [0u8; 1024]).unwrap();
        std::thread::sleep(Duration::from_millis(150));
        assert_eq!(
            reads.load(Ordering::SeqCst),
            1,
            "so o bloco lido deve ser buscado"
        );
        assert_eq!(
            lean.stats().bytes_fetched.load(Ordering::Relaxed),
            block as u64
        );
    }

    #[test]
    fn without_read_ahead_reads_the_same_bytes_across_blocks_and_seeks() {
        let data: Vec<u8> = (0..251u8).cycle().take(1_000_000).collect();
        let (source, reads) = instant_source(data.clone(), None);
        let mut reader = PrefetchReader::without_read_ahead(source, 100_000);

        let mut all = Vec::new();
        reader.read_to_end(&mut all).unwrap();
        assert_eq!(all, data, "leitura sequencial atravessando 10 blocos");
        assert_eq!(
            reads.load(Ordering::SeqCst),
            10,
            "um RangeSource por bloco, sem leitura extra alem do fim conhecido"
        );

        reader.seek(SeekFrom::Start(123_456)).unwrap();
        let mut out = [0u8; 300_000];
        reader.read_exact(&mut out).unwrap();
        assert_eq!(
            &out[..],
            &data[123_456..423_456],
            "seek e leitura que cruza blocos"
        );

        reader.seek(SeekFrom::End(-10)).unwrap();
        let mut tail = Vec::new();
        reader.read_to_end(&mut tail).unwrap();
        assert_eq!(tail, &data[data.len() - 10..]);
    }

    // Non-interleaved MP4 (audio and video stored far apart): the demuxer alternates between the
    // two regions packet by packet. Each region must be fetched once per block, not once per hop.
    #[test]
    fn alternating_between_two_regions_does_not_refetch_on_every_hop() {
        let data: Vec<u8> = (0..251u8).cycle().take(4 * 1024 * 1024).collect();
        let (source, reads) = instant_source(data.clone(), None);
        let mut reader = PrefetchReader::with_block_sizes(source, 256 * 1024, 64 * 1024);
        let video_region = 2 * 1024 * 1024;
        let hops = 300;

        for i in 0..hops {
            let audio_at = i * 700;
            let mut audio = [0u8; 700];
            reader.seek(SeekFrom::Start(audio_at as u64)).unwrap();
            reader.read_exact(&mut audio).unwrap();
            assert_eq!(&audio[..], &data[audio_at..audio_at + 700]);

            let video_at = video_region + i * 5000;
            let mut video = [0u8; 5000];
            reader.seek(SeekFrom::Start(video_at as u64)).unwrap();
            reader.read_exact(&mut video).unwrap();
            assert_eq!(&video[..], &data[video_at..video_at + 5000]);
        }

        // ~210KB of audio and ~1.5MB of video span a few dozen blocks at most; a single-block
        // cache refetched on each of the 600 region switches.
        let fetched = reads.load(Ordering::SeqCst);
        assert!(fetched <= 40, "fetches for {} hops: {fetched}", hops * 2);
    }

    #[test]
    fn prefetch_drained_by_a_seek_is_reused_when_reading_comes_back() {
        let block = 64 * 1024;
        let data: Vec<u8> = (0..251u8).cycle().take(2 * 1024 * 1024).collect();
        let (source, reads) = instant_source(data.clone(), None);
        let mut reader = PrefetchReader::with_block_size(source, block);

        // The first read installs block 0 and starts the read-ahead of the next block.
        reader.read_exact(&mut [0u8; 100]).unwrap();
        // Seeking far away has to wait for that read-ahead before fetching the new offset.
        reader.seek(SeekFrom::Start(1024 * 1024)).unwrap();
        reader.read_exact(&mut [0u8; 100]).unwrap();
        assert_eq!(reads.load(Ordering::SeqCst), 3);

        reader.seek(SeekFrom::Start(block as u64)).unwrap();
        let mut out = [0u8; 1000];
        reader.read_exact(&mut out).unwrap();
        assert_eq!(&out[..], &data[block..block + 1000]);
        assert_eq!(
            reads.load(Ordering::SeqCst),
            3,
            "the read-ahead block was already fetched and must not be fetched again"
        );
    }
}
