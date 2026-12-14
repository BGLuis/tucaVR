//! Offline downloads pause while any player reads from the network (#360).
//!
//! The download worker polls one shared flag. The bridge keeps this record of who wants it on,
//! one entry per player handle plus one for the `download_set_playback_active` C entry point,
//! and hands the worker their OR after every change, so a player that switches to a local file
//! or stops releases only its own entry.

use crate::player_handles::{slot_index, MAX_PLAYERS};

/// `true` when `path` is read through a network client: any URI with a `scheme://` other than
/// `file://`. Local playback passes plain filesystem paths, including `/proc/self/fd/N` for
/// content URIs, so this covers HTTP(S) and DLNA URLs and every scheme the URL field accepts
/// (`rtsp://`, `hls://`, `dash://`…) without listing them.
pub fn is_network_source(path: &str) -> bool {
    let Some((scheme, _)) = path.split_once("://") else {
        return false;
    };
    let mut chars = scheme.chars();
    let valid_scheme = chars.next().is_some_and(|c| c.is_ascii_alphabetic())
        && chars.all(|c| c.is_ascii_alphanumeric() || matches!(c, '+' | '-' | '.'));
    valid_scheme && !scheme.eq_ignore_ascii_case("file")
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub struct NetworkReaders {
    players: [bool; MAX_PLAYERS],
    external: bool,
}

impl NetworkReaders {
    pub const fn new() -> Self {
        Self {
            players: [false; MAX_PLAYERS],
            external: false,
        }
    }

    /// Records whether `handle`'s current source comes from the network; `false` on stop.
    /// Out-of-range handles are ignored.
    pub fn set_player(&mut self, handle: u32, network: bool) {
        if let Some(index) = slot_index(handle) {
            self.players[index] = network;
        }
    }

    pub fn set_external(&mut self, active: bool) {
        self.external = active;
    }

    pub fn reset(&mut self) {
        *self = Self::new();
    }

    pub fn should_pause_downloads(&self) -> bool {
        self.external || self.players.iter().any(|network| *network)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::player_handles::PRIMARY_HANDLE;

    const SECOND: u32 = 1;

    #[test]
    fn network_uris_are_network_sources() {
        for uri in [
            "http://192.168.0.10:8200/MediaItems/42.mkv",
            "https://example.com/movie.mp4",
            "HTTPS://example.com/movie.mp4",
            "rtsp://cam.local/stream",
            "hls://example.com/live.m3u8",
            "dash://example.com/live.mpd",
            "smb://nas/share/movie.mkv",
        ] {
            assert!(is_network_source(uri), "{uri}");
        }
    }

    #[test]
    fn local_paths_are_not_network_sources() {
        for path in [
            "/storage/emulated/0/Movies/movie.mp4",
            "/proc/self/fd/57",
            "file:///storage/emulated/0/Movies/movie.mp4",
            "/storage/emulated/0/Movies/odd://name.mp4",
            "movie.mp4",
            "",
            "://no-scheme",
        ] {
            assert!(!is_network_source(path), "{path}");
        }
    }

    #[test]
    fn empty_record_leaves_downloads_running() {
        assert!(!NetworkReaders::new().should_pause_downloads());
        assert!(!NetworkReaders::default().should_pause_downloads());
    }

    #[test]
    fn primary_switching_from_network_to_local_resumes_downloads() {
        let mut readers = NetworkReaders::new();
        readers.set_player(PRIMARY_HANDLE, true);
        assert!(readers.should_pause_downloads());
        readers.set_player(PRIMARY_HANDLE, false);
        assert!(!readers.should_pause_downloads());
    }

    #[test]
    fn network_on_the_second_player_pauses_while_the_primary_plays_locally() {
        let mut readers = NetworkReaders::new();
        readers.set_player(PRIMARY_HANDLE, false);
        readers.set_player(SECOND, true);
        assert!(readers.should_pause_downloads());
    }

    #[test]
    fn stopping_the_second_player_keeps_the_pause_while_the_primary_streams() {
        let mut readers = NetworkReaders::new();
        readers.set_player(PRIMARY_HANDLE, true);
        readers.set_player(SECOND, true);
        readers.set_player(SECOND, false);
        assert!(readers.should_pause_downloads());
        readers.set_player(PRIMARY_HANDLE, false);
        assert!(!readers.should_pause_downloads());
    }

    #[test]
    fn external_request_holds_the_pause_independently_of_the_players() {
        let mut readers = NetworkReaders::new();
        readers.set_external(true);
        readers.set_player(PRIMARY_HANDLE, true);
        readers.set_player(PRIMARY_HANDLE, false);
        assert!(readers.should_pause_downloads());
        readers.set_external(false);
        assert!(!readers.should_pause_downloads());
    }

    #[test]
    fn out_of_range_handle_changes_nothing() {
        let mut readers = NetworkReaders::new();
        readers.set_player(MAX_PLAYERS as u32, true);
        readers.set_player(u32::MAX, true);
        assert_eq!(readers, NetworkReaders::new());
    }

    #[test]
    fn reset_clears_every_entry() {
        let mut readers = NetworkReaders::new();
        readers.set_player(PRIMARY_HANDLE, true);
        readers.set_player(SECOND, true);
        readers.set_external(true);
        readers.reset();
        assert!(!readers.should_pause_downloads());
    }
}
