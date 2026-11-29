//! Decisão compartilhada entre os 5 protocolos (smb/ftp/sftp/webdav/nfs) para
//! "esta pasta tem alguma mídia reproduzível, recursivamente?" — usada pela poda
//! de pastas vazias na listagem de arquivos (ver `NetworkFolderProber.kt` do lado
//! Kotlin, e `docs/phases` para o histórico da decisão).
//!
//! Each protocol implements its own `scan_has_media` on ONE connection for the whole
//! walk (not one per folder visited, as calling `list_directory` repeatedly from
//! Kotlin would) and only supplies the listing; the breadth-first walk order, the
//! "is this a media file?" decision, the result format, the deadline and the
//! cancellation check live here (`FolderWalk`).
//!
//! Sem limite de profundidade fixo: um cap arbitrário (ex. 2 níveis) erraria para
//! estruturas de pastas organizadas em várias subpastas, escondendo pastas com
//! conteúdo de verdade. O freio contra árvores patologicamente grandes é um
//! deadline de parede (tempo real), não uma contagem de níveis.

use std::collections::VecDeque;
use std::future::Future;
use std::time::{Duration, Instant};

use media_logic::session::InterruptHandle;

/// Extensões de mídia reproduzível — MIRROR de `DirectoryLister.kt`
/// (`VIDEO_EXTENSIONS`/`AUDIO_EXTENSIONS`/`IMAGE_EXTENSIONS`, app/src/main/java/
/// com/tucavr/filebrowser/DirectoryLister.kt). Mesma obrigação de sincronia manual
/// já documentada para o enum `ScreenMode` (ver CLAUDE.md) — uma extensão nova
/// suportada precisa ser adicionada nos dois lugares, ou a poda de pastas de rede
/// passa a esconder pastas que na verdade têm mídia daquele tipo novo.
const MEDIA_EXTENSIONS: &[&str] = &[
    // vídeo
    "mp4", "mkv", "avi", "mov", "webm", "flv", "ts", "m3u8", "mpd", "3gp", "wmv", "mpg", "mpeg",
    "m4v", "m2ts", "mts", "mk3d", // áudio
    "mp3", "flac", "aac", "ogg", "wav", "m4a", "opus", "wma", // imagem
    "jpg", "jpeg", "png", "webp", "gif", "bmp", "heic",
];

/// Deadline de segurança por varredura de subpasta (decisão com o usuário: "tempo
/// máximo, ex. 10s" em vez de um limite de profundidade fixo — ver comentário do
/// módulo). Se estourar, a varredura assume que a pasta PODE ter conteúdo em vez
/// de travar a navegação indefinidamente numa árvore patologicamente grande.
pub const SCAN_DEADLINE: Duration = Duration::from_secs(10);

pub fn deadline_from_now() -> Instant {
    Instant::now() + SCAN_DEADLINE
}

pub fn is_media_filename(name: &str) -> bool {
    match name.rsplit_once('.') {
        Some((_, ext)) if !ext.is_empty() => {
            MEDIA_EXTENSIONS.contains(&ext.to_ascii_lowercase().as_str())
        }
        _ => false,
    }
}

/// Resultado de uma varredura recursiva de pasta.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct ScanResult {
    pub has_media: bool,
    /// false = a varredura bateu no [SCAN_DEADLINE] e ASSUMIU que a pasta tem
    /// conteúdo em vez de concluir — o chamador (Kotlin) usa isso pra dar um TTL de
    /// revalidação mais curto a esse resultado (não é uma resposta definitiva).
    pub completed_fully: bool,
}

impl ScanResult {
    pub fn found() -> Self {
        Self {
            has_media: true,
            completed_fully: true,
        }
    }

    pub fn exhausted_empty() -> Self {
        Self {
            has_media: false,
            completed_fully: true,
        }
    }

    pub fn timed_out_assume_has_media() -> Self {
        Self {
            has_media: true,
            completed_fully: false,
        }
    }

    /// Outcome of a finished walk. A skipped folder (listing error mid-walk) means
    /// "empty" cannot be claimed: report the same short-TTL "assume media" result as a timeout.
    pub fn from_walk(found: bool, timed_out: bool, skipped_unreadable: bool) -> Self {
        if found {
            Self::found()
        } else if timed_out || skipped_unreadable {
            Self::timed_out_assume_has_media()
        } else {
            Self::exhausted_empty()
        }
    }
}

/// One child of a listed folder, as the walk needs it. `D` is whatever the protocol needs to list
/// that folder later: a path, or a path plus a file handle.
pub enum WalkEntry<D> {
    Dir(D),
    Media,
    Other,
}

/// Breadth-first walk state shared by the five `scan_has_media`. Breadth-first because the
/// deadline is shared by the whole walk: depth-first spent it inside the first deep subtree of
/// non-media folders and gave up before listing its shallow siblings.
pub struct FolderWalk<D> {
    queue: VecDeque<D>,
    deadline: Instant,
    cancel: InterruptHandle,
    found: bool,
    timed_out: bool,
    skipped_unreadable: bool,
    cancelled: bool,
}

impl<D> FolderWalk<D> {
    pub fn new(start: D, cancel: InterruptHandle) -> Self {
        Self::with_deadline(start, cancel, deadline_from_now())
    }

    fn with_deadline(start: D, cancel: InterruptHandle, deadline: Instant) -> Self {
        Self {
            queue: VecDeque::from([start]),
            deadline,
            cancel,
            found: false,
            timed_out: false,
            skipped_unreadable: false,
            cancelled: false,
        }
    }

    /// The next folder to list, or `None` once the walk is over: media found, tree exhausted,
    /// deadline passed, or cancelled.
    pub fn next_dir(&mut self) -> Option<D> {
        if self.found || self.cancelled {
            return None;
        }
        if self.cancel.is_stopped() {
            self.cancelled = true;
            return None;
        }
        if self.queue.is_empty() {
            return None;
        }
        if Instant::now() > self.deadline {
            self.timed_out = true;
            return None;
        }
        self.queue.pop_front()
    }

    /// Records the listing of the folder `next_dir` returned. Stops at the first media file.
    pub fn visit(&mut self, entries: impl IntoIterator<Item = WalkEntry<D>>) {
        for entry in entries {
            match entry {
                WalkEntry::Dir(dir) => self.queue.push_back(dir),
                WalkEntry::Media => {
                    self.found = true;
                    return;
                }
                WalkEntry::Other => {}
            }
        }
    }

    /// The folder `next_dir` returned could not be listed.
    pub fn skip_unreadable(&mut self) {
        self.skipped_unreadable = true;
    }

    /// Marks the walk as cancelled when a listing was abandoned half-way (see `until_cancelled`).
    pub fn abandon(&mut self) {
        self.cancelled = true;
    }

    pub fn cancel_handle(&self) -> &InterruptHandle {
        &self.cancel
    }

    pub fn skipped_unreadable(&self) -> bool {
        self.skipped_unreadable
    }

    pub fn was_cancelled(&self) -> bool {
        self.cancelled
    }

    /// A cancelled walk proved nothing, so it reports the same short-TTL "assume media" result as
    /// a timeout (Kotlin discards it anyway, since its coroutine is gone).
    pub fn result(&self) -> ScanResult {
        ScanResult::from_walk(
            self.found,
            self.timed_out || self.cancelled,
            self.skipped_unreadable,
        )
    }

    /// Drives the walk with a blocking `list`; for clients without an async API (FTP, NFS, WebDAV).
    /// Cancellation is checked between listings, so it waits for the listing in flight.
    pub fn run_blocking<E>(
        mut self,
        mut list: impl FnMut(&D) -> Result<Vec<WalkEntry<D>>, E>,
    ) -> ScanResult {
        while let Some(dir) = self.next_dir() {
            match list(&dir) {
                Ok(entries) => self.visit(entries),
                Err(_) => self.skip_unreadable(),
            }
        }
        self.result()
    }
}

const CANCEL_POLL_INTERVAL: Duration = Duration::from_millis(25);

/// Runs `fut` until it completes or `cancel` stops, whichever comes first (`None` when cancelled).
/// `InterruptHandle` is a plain flag with no waker, so it is polled every `CANCEL_POLL_INTERVAL`.
pub async fn until_cancelled<F: Future>(fut: F, cancel: &InterruptHandle) -> Option<F::Output> {
    if cancel.is_stopped() {
        return None;
    }
    let watch = async {
        while !cancel.is_stopped() {
            tokio::time::sleep(CANCEL_POLL_INTERVAL).await;
        }
    };
    tokio::select! {
        biased;
        () = watch => None,
        output = fut => Some(output),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::cell::Cell;
    use std::collections::HashMap;

    #[test]
    fn recognizes_video_audio_and_image_extensions_case_insensitively() {
        assert!(is_media_filename("movie.mp4"));
        assert!(is_media_filename("MOVIE.MKV"));
        assert!(is_media_filename("song.flac"));
        assert!(is_media_filename("photo.HEIC"));
    }

    #[test]
    fn rejects_non_media_and_extensionless_names() {
        assert!(!is_media_filename("readme.txt"));
        assert!(!is_media_filename("archive.zip"));
        assert!(!is_media_filename("no_extension"));
        assert!(!is_media_filename(".hidden"));
        assert!(!is_media_filename(""));
    }

    #[test]
    fn found_and_exhausted_and_timed_out_report_the_expected_flags() {
        assert_eq!(
            ScanResult::found(),
            ScanResult {
                has_media: true,
                completed_fully: true
            }
        );
        assert_eq!(
            ScanResult::exhausted_empty(),
            ScanResult {
                has_media: false,
                completed_fully: true
            }
        );
        assert_eq!(
            ScanResult::timed_out_assume_has_media(),
            ScanResult {
                has_media: true,
                completed_fully: false
            }
        );
    }

    #[test]
    fn a_walk_that_skipped_unreadable_folders_never_claims_empty() {
        assert_eq!(
            ScanResult::from_walk(false, false, true),
            ScanResult::timed_out_assume_has_media()
        );
        assert_eq!(
            ScanResult::from_walk(false, true, false),
            ScanResult::timed_out_assume_has_media()
        );
        assert_eq!(
            ScanResult::from_walk(false, false, false),
            ScanResult::exhausted_empty()
        );
        assert_eq!(
            ScanResult::from_walk(true, false, true),
            ScanResult::found()
        );
    }

    /// A fake share: folder path -> (child folder names, file names).
    type Tree = HashMap<String, (Vec<String>, Vec<&'static str>)>;

    fn join(parent: &str, child: &str) -> String {
        if parent.is_empty() {
            child.to_string()
        } else {
            format!("{parent}/{child}")
        }
    }

    fn list_tree(tree: &Tree, dir: &str) -> Result<Vec<WalkEntry<String>>, String> {
        let (dirs, files) = tree.get(dir).ok_or("no such folder")?;
        Ok(dirs
            .iter()
            .map(|d| WalkEntry::Dir(join(dir, d)))
            .chain(files.iter().map(|f| {
                if is_media_filename(f) {
                    WalkEntry::Media
                } else {
                    WalkEntry::Other
                }
            }))
            .collect())
    }

    /// Root holds `shallow/` (one video) listed before `deep/`, a chain of `depth` folders with
    /// no media at all.
    fn shallow_media_next_to_deep_empty_chain(depth: usize) -> Tree {
        let mut tree = Tree::new();
        tree.insert(
            String::new(),
            (vec!["shallow".into(), "deep".into()], vec!["notes.txt"]),
        );
        tree.insert("shallow".into(), (vec![], vec!["movie.mkv"]));
        let mut path = "deep".to_string();
        for _ in 0..depth {
            tree.insert(path.clone(), (vec!["d".into()], vec!["readme.txt"]));
            path = join(&path, "d");
        }
        tree.insert(path, (vec![], vec![]));
        tree
    }

    // Depth-first popped `deep/` (pushed last) first and listed all 10 000 levels of it before
    // reaching `shallow/`; on a real share that burned the 10 s deadline and reported a guess.
    #[test]
    fn media_in_a_shallow_sibling_is_found_before_descending_a_deep_one() {
        let tree = shallow_media_next_to_deep_empty_chain(10_000);
        let listings = Cell::new(0usize);
        let result = FolderWalk::new(String::new(), InterruptHandle::new()).run_blocking(|dir| {
            listings.set(listings.get() + 1);
            list_tree(&tree, dir)
        });
        assert_eq!(result, ScanResult::found());
        assert!(
            listings.get() <= 3,
            "root, then its two children at most; listed {} folders",
            listings.get()
        );
    }

    #[test]
    fn a_tree_without_media_is_walked_to_the_end_and_reported_empty() {
        let mut tree = shallow_media_next_to_deep_empty_chain(50);
        tree.insert("shallow".into(), (vec![], vec!["cover.txt"]));
        let listings = Cell::new(0usize);
        let result = FolderWalk::new(String::new(), InterruptHandle::new()).run_blocking(|dir| {
            listings.set(listings.get() + 1);
            list_tree(&tree, dir)
        });
        assert_eq!(result, ScanResult::exhausted_empty());
        assert_eq!(listings.get(), tree.len());
    }

    #[test]
    fn an_unreadable_folder_turns_empty_into_assume_media() {
        let mut tree = shallow_media_next_to_deep_empty_chain(3);
        tree.insert("shallow".into(), (vec!["locked".into()], vec![]));
        let result = FolderWalk::new(String::new(), InterruptHandle::new())
            .run_blocking(|dir| list_tree(&tree, dir));
        assert_eq!(result, ScanResult::timed_out_assume_has_media());
    }

    #[test]
    fn a_passed_deadline_stops_the_walk_and_assumes_media() {
        let mut walk = FolderWalk::with_deadline(
            String::new(),
            InterruptHandle::new(),
            Instant::now() - Duration::from_millis(1),
        );
        assert!(walk.next_dir().is_none());
        assert_eq!(walk.result(), ScanResult::timed_out_assume_has_media());
    }

    // Kotlin cancels the scan of a folder the user scrolled past; the permit it holds must come
    // back fast even while the walk is busy listing. n = 10, the maximum counts.
    #[test]
    fn a_cancelled_walk_returns_within_200_ms() {
        const LISTING_TIME: Duration = Duration::from_millis(20);
        let mut worst = Duration::ZERO;
        for _ in 0..10 {
            let cancel = InterruptHandle::new();
            let canceller = cancel.clone();
            let trigger = std::thread::spawn(move || {
                std::thread::sleep(Duration::from_millis(100));
                let at = Instant::now();
                canceller.trigger_stop();
                at
            });
            // An endless tree: every folder has two subfolders and no media.
            let result = FolderWalk::new(String::new(), cancel).run_blocking(|dir: &String| {
                std::thread::sleep(LISTING_TIME);
                Ok::<_, String>(vec![
                    WalkEntry::Dir(join(dir, "a")),
                    WalkEntry::Dir(join(dir, "b")),
                    WalkEntry::Other,
                ])
            });
            let returned_at = Instant::now();
            let cancelled_at = trigger.join().unwrap();
            assert_eq!(result, ScanResult::timed_out_assume_has_media());
            worst = worst.max(returned_at - cancelled_at);
        }
        assert!(
            worst <= Duration::from_millis(200),
            "worst stop latency {worst:?}"
        );
    }

    #[test]
    fn a_walk_cancelled_before_it_starts_lists_nothing() {
        let cancel = InterruptHandle::new();
        cancel.trigger_stop();
        let listings = Cell::new(0usize);
        let result = FolderWalk::new(String::new(), cancel).run_blocking(|_: &String| {
            listings.set(listings.get() + 1);
            Ok::<_, String>(vec![WalkEntry::Media])
        });
        assert_eq!(listings.get(), 0);
        assert_eq!(result, ScanResult::timed_out_assume_has_media());
    }

    // SMB and SFTP race each listing against the token, so a listing stuck on a dead server
    // does not hold the scan until the protocol timeout.
    #[test]
    fn until_cancelled_abandons_a_listing_that_never_returns() {
        let runtime = tokio::runtime::Builder::new_current_thread()
            .enable_time()
            .build()
            .unwrap();
        let cancel = InterruptHandle::new();
        let canceller = cancel.clone();
        let started = Instant::now();
        let output = runtime.block_on(async {
            tokio::spawn(async move {
                tokio::time::sleep(Duration::from_millis(50)).await;
                canceller.trigger_stop();
            });
            until_cancelled(std::future::pending::<()>(), &cancel).await
        });
        assert!(output.is_none());
        assert!(started.elapsed() <= Duration::from_millis(200));

        let ready = runtime.block_on(until_cancelled(async { 42 }, &InterruptHandle::new()));
        assert_eq!(ready, Some(42));
    }

    #[test]
    fn until_cancelled_never_polls_fut_when_already_stopped() {
        let runtime = tokio::runtime::Builder::new_current_thread()
            .enable_time()
            .build()
            .unwrap();
        for _ in 0..50 {
            let cancel = InterruptHandle::new();
            cancel.trigger_stop();
            let polled = std::sync::Arc::new(std::sync::atomic::AtomicBool::new(false));
            let polled_c = polled.clone();
            let out = runtime.block_on(until_cancelled(
                async move {
                    polled_c.store(true, std::sync::atomic::Ordering::SeqCst);
                    std::future::pending::<()>().await
                },
                &cancel,
            ));
            assert!(out.is_none());
            assert!(
                !polled.load(std::sync::atomic::Ordering::SeqCst),
                "an already-stopped token must not poll the listing future"
            );
        }
    }

    #[test]
    fn media_extensions_contain_m4v_m2ts_mts_mk3d_and_exclude_vob_asf() {
        for ext in &["m4v", "m2ts", "mts", "mk3d"] {
            assert!(
                MEDIA_EXTENSIONS.contains(ext),
                "MEDIA_EXTENSIONS should contain {ext}"
            );
        }
        for ext in &["vob", "asf"] {
            assert!(
                !MEDIA_EXTENSIONS.contains(ext),
                "MEDIA_EXTENSIONS must not contain {ext}"
            );
        }
    }
}
