//! Session-scoped, thread-safe subtitle store for inline embedded stream
//! demuxing and synchronous external subtitle files (#306).
//!
//! Embedded container subtitle packets are decoded directly inside the playback
//! demux thread as video/audio packets flow past, avoiding a second connection
//! or full-file linear scan. Each embedded container stream gets its own cached
//! buffer so switching between text/ASS tracks is instantaneous without seeking
//! or re-reading the file.

use crate::subtitle::{find_active_cue, SubtitleEntry};
use crate::subtitle_ass::{find_active_ass_event, AssEvent, AssScriptInfo, AssStyle, AssSubtitle};
use crate::subtitle_pgs::{find_active_pgs, PgsStreamEvent, PgsSubtitle};
use std::collections::HashMap;
use std::sync::{Arc, Mutex, MutexGuard, PoisonError};

/// Caps decoded PGS bitmap cues retained per stream (~15-20 MiB worst case) so
/// long Blu-ray playback never accumulates hundreds of megabytes of RGBA buffers.
/// Seeking behind the retained window re-demuxes and re-decodes those cues inline.
pub const MAX_CACHED_PGS_CUES: usize = 64;

/// Complete subtitle payload produced by a synchronous external file load.
#[derive(Debug, Clone)]
pub enum SubtitleData {
    Text(Vec<SubtitleEntry>),
    Ass(AssSubtitle),
    Pgs(Vec<PgsSubtitle>),
}

impl SubtitleData {
    pub fn cue_count(&self) -> usize {
        match self {
            SubtitleData::Text(entries) => entries.len(),
            SubtitleData::Ass(ass) => ass.events.len(),
            SubtitleData::Pgs(pgs) => pgs.len(),
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
enum ActiveSubtitleSource {
    #[default]
    None,
    External,
    EmbeddedStream(usize),
}

#[derive(Default)]
struct EmbeddedStreamBuffer {
    entries: Vec<SubtitleEntry>,
    ass: Option<AssSubtitle>,
    pgs: Vec<PgsSubtitle>,
    // `pgs` is in insertion order, not playback order: a cue re-decoded after a backward seek
    // replaces its cached copy in place, so `CloseAt` must find the open cue by its start.
    open_pgs_start_ms: Option<u64>,
}

impl EmbeddedStreamBuffer {
    fn insert_text(&mut self, entry: SubtitleEntry) {
        insert_sorted_unique_entry(&mut self.entries, entry);
    }

    fn init_ass(
        &mut self,
        script_info: AssScriptInfo,
        styles: Vec<AssStyle>,
        initial_events: Vec<AssEvent>,
    ) {
        let mut ass = AssSubtitle {
            script_info,
            styles,
            events: Vec::new(),
        };
        for ev in initial_events {
            let fallback = ass_event_to_entry(&ev);
            insert_sorted_unique_ass(&mut ass.events, ev);
            if let Some(entry) = fallback {
                insert_sorted_unique_entry(&mut self.entries, entry);
            }
        }
        self.ass = Some(ass);
    }

    fn insert_ass(&mut self, event: AssEvent) {
        let fallback = ass_event_to_entry(&event);
        let ass = self.ass.get_or_insert_with(|| AssSubtitle {
            script_info: AssScriptInfo::default(),
            styles: vec![AssStyle::default()],
            events: Vec::new(),
        });
        insert_sorted_unique_ass(&mut ass.events, event);
        if let Some(entry) = fallback {
            insert_sorted_unique_entry(&mut self.entries, entry);
        }
    }

    fn apply_pgs_event(&mut self, event: PgsStreamEvent) {
        match event {
            PgsStreamEvent::CloseAt(pts_ms) => {
                let Some(open_start) = self.open_pgs_start_ms.take() else {
                    return;
                };
                if let Some(open) = self
                    .pgs
                    .iter_mut()
                    .find(|p| p.start_ms == open_start && p.end_ms == u64::MAX)
                {
                    open.end_ms = pts_ms.max(open.start_ms);
                }
            }
            PgsStreamEvent::Open(sub) => {
                self.open_pgs_start_ms = Some(sub.start_ms);
                if let Some(existing) = self.pgs.iter_mut().find(|p| p.start_ms == sub.start_ms) {
                    *existing = sub;
                    return;
                }
                if self.pgs.len() >= MAX_CACHED_PGS_CUES {
                    self.pgs.remove(0);
                }
                self.pgs.push(sub);
            }
        }
    }

    fn drop_unclosed_pgs(&mut self) {
        self.pgs.retain(|p| p.end_ms != u64::MAX);
        self.open_pgs_start_ms = None;
    }
}

#[derive(Default)]
struct SubtitleStoreInner {
    session_generation: u64,
    active_source: ActiveSubtitleSource,
    external_entries: Option<Vec<SubtitleEntry>>,
    external_ass: Option<AssSubtitle>,
    external_pgs: Option<Vec<PgsSubtitle>>,
    embedded: HashMap<usize, EmbeddedStreamBuffer>,
}

impl SubtitleStoreInner {
    fn reset_all(&mut self) -> u64 {
        self.session_generation = self.session_generation.wrapping_add(1);
        self.active_source = ActiveSubtitleSource::None;
        self.external_entries = None;
        self.external_ass = None;
        self.external_pgs = None;
        self.embedded.clear();
        self.session_generation
    }
}

/// Shared, cheaply cloneable subtitle store protected by its own short-lived
/// mutex (held only for in-memory cue writes and lookups, never across I/O).
#[derive(Clone, Default)]
pub struct SubtitleStore {
    inner: Arc<Mutex<SubtitleStoreInner>>,
}

impl SubtitleStore {
    pub fn new() -> Self {
        Self::default()
    }

    fn lock(&self) -> MutexGuard<'_, SubtitleStoreInner> {
        self.inner.lock().unwrap_or_else(PoisonError::into_inner)
    }

    /// Starts a new playback session, clearing external and embedded buffers
    /// and returning the new generation token for `demux_thread`.
    pub fn begin_session(&self) -> u64 {
        self.lock().reset_all()
    }

    /// Clears all subtitle state when playback stops.
    pub fn clear_session(&self) {
        self.lock().reset_all();
    }

    /// Disables subtitle display without discarding cached embedded cues, so
    /// re-enabling an embedded track shows already-demuxed cues immediately.
    pub fn clear_selection(&self) {
        self.lock().active_source = ActiveSubtitleSource::None;
    }

    /// Selects an embedded container stream by its demuxer `stream_index`.
    /// Preserves all cached embedded stream buffers so track switching is instant.
    pub fn select_embedded_stream(&self, stream_index: usize) {
        self.lock().active_source = ActiveSubtitleSource::EmbeddedStream(stream_index);
    }

    /// Installs a synchronously loaded external subtitle file and activates it.
    pub fn set_external(&self, data: SubtitleData) {
        let mut inner = self.lock();
        inner.external_entries = None;
        inner.external_ass = None;
        inner.external_pgs = None;
        match data {
            SubtitleData::Text(mut entries) => {
                if !entries.windows(2).all(|w| w[0].start_ms <= w[1].start_ms) {
                    entries.sort_by_key(|e| e.start_ms);
                }
                inner.external_entries = Some(entries);
            }
            SubtitleData::Ass(ass) => {
                inner.external_entries = Some(ass.to_subtitle_entries());
                inner.external_ass = Some(ass);
            }
            SubtitleData::Pgs(pgs) => {
                inner.external_pgs = Some(pgs);
            }
        }
        inner.active_source = ActiveSubtitleSource::External;
    }

    /// Returns `true` when `stream_index` is the currently selected embedded track.
    pub fn is_embedded_stream_selected(&self, stream_index: usize) -> bool {
        self.lock().active_source == ActiveSubtitleSource::EmbeddedStream(stream_index)
    }

    /// Initializes ASS header metadata for an embedded stream in `session_gen`.
    pub fn init_embedded_ass(
        &self,
        session_gen: u64,
        stream_index: usize,
        script_info: AssScriptInfo,
        styles: Vec<AssStyle>,
        initial_events: Vec<AssEvent>,
    ) -> bool {
        let mut inner = self.lock();
        if inner.session_generation != session_gen {
            return false;
        }
        inner.embedded.entry(stream_index).or_default().init_ass(
            script_info,
            styles,
            initial_events,
        );
        true
    }

    /// Pushes one plain-text/MovText cue decoded inline by `demux_thread`.
    pub fn push_embedded_text(
        &self,
        session_gen: u64,
        stream_index: usize,
        entry: SubtitleEntry,
    ) -> bool {
        let mut inner = self.lock();
        if inner.session_generation != session_gen {
            return false;
        }
        inner
            .embedded
            .entry(stream_index)
            .or_default()
            .insert_text(entry);
        true
    }

    /// Pushes one ASS event decoded inline by `demux_thread`.
    pub fn push_embedded_ass(
        &self,
        session_gen: u64,
        stream_index: usize,
        event: AssEvent,
    ) -> bool {
        let mut inner = self.lock();
        if inner.session_generation != session_gen {
            return false;
        }
        inner
            .embedded
            .entry(stream_index)
            .or_default()
            .insert_ass(event);
        true
    }

    /// Applies PGS stream events (`Open` / `CloseAt`) decoded inline by `demux_thread`.
    pub fn apply_embedded_pgs_events(
        &self,
        session_gen: u64,
        stream_index: usize,
        events: Vec<PgsStreamEvent>,
    ) -> bool {
        let mut inner = self.lock();
        if inner.session_generation != session_gen {
            return false;
        }
        let buf = inner.embedded.entry(stream_index).or_default();
        for ev in events {
            buf.apply_pgs_event(ev);
        }
        true
    }

    /// Drops any still-open (`end_ms == u64::MAX`) PGS cues on seek so a pre-seek
    /// bitmap cannot linger across the new playback position.
    pub fn drop_unclosed_pgs_on_seek(&self, session_gen: u64) {
        let mut inner = self.lock();
        if inner.session_generation != session_gen {
            return;
        }
        for buf in inner.embedded.values_mut() {
            buf.drop_unclosed_pgs();
        }
    }

    /// Returns the active plain-text subtitle cue at `pts_ms + offset_ms`.
    pub fn active_text(&self, pts_ms: i64, offset_ms: i64) -> Option<String> {
        let inner = self.lock();
        let entries = match inner.active_source {
            ActiveSubtitleSource::None => return None,
            ActiveSubtitleSource::External => inner.external_entries.as_deref()?,
            ActiveSubtitleSource::EmbeddedStream(idx) => {
                inner.embedded.get(&idx)?.entries.as_slice()
            }
        };
        find_active_cue(entries, pts_ms, offset_ms).map(|c| c.text.clone())
    }

    /// Invokes `f` with the active PGS bitmap cue (if any) without cloning its
    /// RGBA buffer.
    pub fn with_active_pgs<R>(
        &self,
        pts_ms: i64,
        offset_ms: i64,
        f: impl FnOnce(&PgsSubtitle) -> R,
    ) -> Option<R> {
        let inner = self.lock();
        let pgs = match inner.active_source {
            ActiveSubtitleSource::None => return None,
            ActiveSubtitleSource::External => inner.external_pgs.as_deref()?,
            ActiveSubtitleSource::EmbeddedStream(idx) => inner.embedded.get(&idx)?.pgs.as_slice(),
        };
        let active = find_active_pgs(pgs, pts_ms, offset_ms)?;
        Some(f(active))
    }

    /// Invokes `f` with the active ASS event and its `AssScriptInfo` (if any).
    pub fn with_active_ass_event<R>(
        &self,
        pts_ms: i64,
        offset_ms: i64,
        f: impl FnOnce(&AssEvent, &AssScriptInfo) -> R,
    ) -> Option<R> {
        let inner = self.lock();
        let ass = match inner.active_source {
            ActiveSubtitleSource::None => return None,
            ActiveSubtitleSource::External => inner.external_ass.as_ref()?,
            ActiveSubtitleSource::EmbeddedStream(idx) => inner.embedded.get(&idx)?.ass.as_ref()?,
        };
        let event = find_active_ass_event(ass, pts_ms, offset_ms)?;
        Some(f(event, &ass.script_info))
    }
}

fn ass_event_to_entry(e: &AssEvent) -> Option<SubtitleEntry> {
    if e.end_ms < e.start_ms || e.text.trim().is_empty() {
        return None;
    }
    Some(SubtitleEntry {
        index: 0,
        start_ms: e.start_ms,
        end_ms: e.end_ms,
        text: e.text.clone(),
    })
}

fn insert_sorted_unique_entry(entries: &mut Vec<SubtitleEntry>, entry: SubtitleEntry) {
    let start_pos = entries.partition_point(|e| e.start_ms < entry.start_ms);
    let mut scan = start_pos;
    while let Some(existing) = entries.get(scan) {
        if existing.start_ms != entry.start_ms {
            break;
        }
        if existing.end_ms == entry.end_ms && existing.text == entry.text {
            return;
        }
        scan += 1;
    }
    entries.insert(scan, entry);
}

fn insert_sorted_unique_ass(events: &mut Vec<AssEvent>, event: AssEvent) {
    let start_pos = events.partition_point(|e| e.start_ms < event.start_ms);
    let mut scan = start_pos;
    while let Some(existing) = events.get(scan) {
        if existing.start_ms != event.start_ms {
            break;
        }
        if existing.end_ms == event.end_ms
            && existing.layer == event.layer
            && existing.text == event.text
        {
            return;
        }
        scan += 1;
    }
    events.insert(scan, event);
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::subtitle_ass::{
        ass_document_from_mkv_packets, parse_ass, AssStreamParser, MkvAssPacket,
    };
    use crate::subtitle_pgs::{parse_pgs_packets, PgsPacket, PgsStreamDecoder};

    fn entry(index: u32, start_ms: u64, end_ms: u64, text: &str) -> SubtitleEntry {
        SubtitleEntry {
            index,
            start_ms,
            end_ms,
            text: text.to_string(),
        }
    }

    fn pgs_cue(start_ms: u64, end_ms: u64, pixel_r: u8) -> PgsSubtitle {
        PgsSubtitle {
            start_ms,
            end_ms,
            screen_width: 1920,
            screen_height: 1080,
            x: 100,
            y: 900,
            width: 1,
            height: 1,
            rgba: vec![pixel_r, 0, 0, 255],
        }
    }

    #[test]
    fn switching_between_embedded_streams_shows_cached_cues_immediately() {
        let store = SubtitleStore::new();
        let session = store.begin_session();

        // Demux thread feeds both embedded streams (e.g. Track 0 HI and Track 1 normal)
        // around the current playback position (21:52 = 1_312_000 ms).
        assert!(store.push_embedded_text(
            session,
            2,
            entry(1, 1_310_000, 1_315_000, "[music] Hello")
        ));
        assert!(store.push_embedded_text(session, 3, entry(1, 1_310_000, 1_315_000, "Hello")));

        store.select_embedded_stream(3);
        assert_eq!(store.active_text(1_312_000, 0).as_deref(), Some("Hello"));

        // Instant switch to stream 2 without re-reading the file.
        store.select_embedded_stream(2);
        assert_eq!(
            store.active_text(1_312_000, 0).as_deref(),
            Some("[music] Hello")
        );

        // Disabling and re-enabling keeps cached cues available.
        store.clear_selection();
        assert_eq!(store.active_text(1_312_000, 0), None);
        store.select_embedded_stream(3);
        assert_eq!(store.active_text(1_312_000, 0).as_deref(), Some("Hello"));
    }

    #[test]
    fn backward_seek_deduplicates_cues_and_maintains_sorted_order() {
        let store = SubtitleStore::new();
        let session = store.begin_session();
        store.select_embedded_stream(2);

        assert!(store.push_embedded_text(session, 2, entry(1, 5_000, 7_000, "second")));
        assert!(store.push_embedded_text(session, 2, entry(2, 1_000, 3_000, "first")));
        // Re-demuxing after seeking back produces the exact same packet again.
        assert!(store.push_embedded_text(session, 2, entry(3, 5_000, 7_000, "second")));

        assert_eq!(store.active_text(1_500, 0).as_deref(), Some("first"));
        assert_eq!(store.active_text(5_500, 0).as_deref(), Some("second"));
        assert_eq!(store.lock().embedded.get(&2).unwrap().entries.len(), 2);
    }

    #[test]
    fn new_session_rejects_stale_demux_writes_and_clears_previous_cues() {
        let store = SubtitleStore::new();
        let gen1 = store.begin_session();
        store.select_embedded_stream(2);
        assert!(store.push_embedded_text(gen1, 2, entry(1, 1_000, 4_000, "video A")));
        assert_eq!(store.active_text(2_000, 0).as_deref(), Some("video A"));

        let gen2 = store.begin_session();
        store.select_embedded_stream(2);
        assert_eq!(store.active_text(2_000, 0), None);

        // Stale packet from gen1 must be ignored.
        assert!(!store.push_embedded_text(gen1, 2, entry(2, 1_000, 4_000, "stale A")));
        assert_eq!(store.active_text(2_000, 0), None);

        assert!(store.push_embedded_text(gen2, 2, entry(1, 1_000, 4_000, "video B")));
        assert_eq!(store.active_text(2_000, 0).as_deref(), Some("video B"));
    }

    #[test]
    fn external_subtitle_overrides_embedded_until_switched_back() {
        let store = SubtitleStore::new();
        let session = store.begin_session();
        assert!(store.push_embedded_text(session, 2, entry(1, 0, 5_000, "embedded")));
        store.select_embedded_stream(2);

        store.set_external(SubtitleData::Text(vec![entry(1, 0, 5_000, "external srt")]));
        assert!(!store.is_embedded_stream_selected(2));
        assert_eq!(store.active_text(2_000, 0).as_deref(), Some("external srt"));

        // Switching back to the embedded stream restores its cached cues.
        store.select_embedded_stream(2);
        assert!(store.is_embedded_stream_selected(2));
        assert_eq!(store.active_text(2_000, 0).as_deref(), Some("embedded"));
    }

    #[test]
    fn inline_ass_stream_matches_full_document_parse_and_deduplicates() {
        let header = "\
[Script Info]
PlayResX: 1920
PlayResY: 1080

[V4+ Styles]
Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, MarginV, Encoding
Style: Default,Arial,48,&H00FFFFFF,&H000000FF,&H00000000,&H00000000,0,0,0,0,100,100,0,0,1,2,0,2,10,10,10,1
";
        let packets = vec![
            MkvAssPacket {
                start_ms: 1_000,
                end_ms: 3_000,
                body: "0,0,Default,,0,0,0,,Hello, world!".to_string(),
            },
            MkvAssPacket {
                start_ms: 4_000,
                end_ms: 6_500,
                body: "1,1,Default,,0,0,0,,{\\i1}Second line{\\i0}".to_string(),
            },
        ];

        let expected = parse_ass(&ass_document_from_mkv_packets(header, &packets));

        let mut parser = AssStreamParser::from_header(header);
        let store = SubtitleStore::new();
        let session = store.begin_session();
        store.select_embedded_stream(4);

        assert!(store.init_embedded_ass(
            session,
            4,
            parser.script_info().clone(),
            parser.styles().to_vec(),
            parser.take_initial_events(),
        ));

        for pkt in &packets {
            let ev = parser.parse_packet(pkt).expect("ASS event");
            assert!(store.push_embedded_ass(session, 4, ev));
        }
        // Duplicate packet after seek must not duplicate events.
        let dup = parser.parse_packet(&packets[0]).expect("duplicate ASS");
        assert!(store.push_embedded_ass(session, 4, dup));

        assert_eq!(
            store.active_text(1_500, 0).as_deref(),
            Some("Hello, world!")
        );
        let resolved = store.with_active_ass_event(5_000, 0, |ev, info| {
            (ev.text.clone(), ev.layer, info.play_res_x, info.play_res_y)
        });
        assert_eq!(resolved, Some(("Second line".to_string(), 1, 1920, 1080)));
        assert_eq!(
            store.lock().embedded.get(&4).unwrap().ass.as_ref(),
            Some(&expected)
        );
    }

    #[test]
    fn inline_pgs_opens_immediately_closes_on_clear_drops_open_on_seek_and_bounds_cache() {
        let mut pcs_open = Vec::new();
        pcs_open.extend_from_slice(&1920u16.to_be_bytes());
        pcs_open.extend_from_slice(&1080u16.to_be_bytes());
        pcs_open.extend_from_slice(&[0x10, 0, 1, 0x80, 0, 0, 1]);
        pcs_open.extend_from_slice(&0u16.to_be_bytes());
        pcs_open.extend_from_slice(&[0, 0]);
        pcs_open.extend_from_slice(&10u16.to_be_bytes());
        pcs_open.extend_from_slice(&20u16.to_be_bytes());

        let pds = vec![0u8, 0, 1, 235, 128, 128, 255];
        let mut ods = vec![0, 0, 0, 0xC0, 0, 0, 6];
        ods.extend_from_slice(&1u16.to_be_bytes());
        ods.extend_from_slice(&1u16.to_be_bytes());
        ods.extend_from_slice(&[1, 0]);

        let mut pcs_close = Vec::new();
        pcs_close.extend_from_slice(&1920u16.to_be_bytes());
        pcs_close.extend_from_slice(&1080u16.to_be_bytes());
        pcs_close.extend_from_slice(&[0x10, 0, 2, 0x00, 0, 0, 0]);

        let frame_seg = |kind: u8, payload: &[u8]| -> Vec<u8> {
            let mut v = Vec::with_capacity(3 + payload.len());
            v.push(kind);
            v.extend_from_slice(&(payload.len() as u16).to_be_bytes());
            v.extend_from_slice(payload);
            v
        };

        let mut pkt1_data = Vec::new();
        pkt1_data.extend_from_slice(&frame_seg(0x16, &pcs_open));
        pkt1_data.extend_from_slice(&frame_seg(0x14, &pds));
        pkt1_data.extend_from_slice(&frame_seg(0x15, &ods));
        pkt1_data.extend_from_slice(&frame_seg(0x80, &[]));

        let mut pkt2_data = Vec::new();
        pkt2_data.extend_from_slice(&frame_seg(0x16, &pcs_close));
        pkt2_data.extend_from_slice(&frame_seg(0x80, &[]));

        let packets = vec![
            PgsPacket {
                pts_ms: 1_000,
                data: pkt1_data,
            },
            PgsPacket {
                pts_ms: 3_000,
                data: pkt2_data,
            },
        ];

        assert_eq!(parse_pgs_packets(&packets).len(), 1);

        let mut decoder = PgsStreamDecoder::new();
        let store = SubtitleStore::new();
        let session = store.begin_session();
        store.select_embedded_stream(5);

        // Opening display set is visible immediately (without waiting for the closing set).
        let mut events = Vec::new();
        decoder.push_packet_events(&packets[0], &mut events);
        assert!(store.apply_embedded_pgs_events(session, 5, std::mem::take(&mut events)));
        assert_eq!(
            store.with_active_pgs(2_000, 0, |p| (p.start_ms, p.end_ms, p.x, p.y)),
            Some((1_000, u64::MAX, 10, 20))
        );

        // Closing display set updates end_ms to 3_000.
        decoder.push_packet_events(&packets[1], &mut events);
        assert!(store.apply_embedded_pgs_events(session, 5, std::mem::take(&mut events)));
        assert_eq!(store.with_active_pgs(2_000, 0, |p| p.end_ms), Some(3_000));
        assert_eq!(store.with_active_pgs(3_500, 0, |_| ()), None);

        // An unclosed cue is dropped on seek so it cannot bleed into a later timestamp.
        assert!(store.apply_embedded_pgs_events(
            session,
            5,
            vec![PgsStreamEvent::Open(pgs_cue(10_000, u64::MAX, 128))]
        ));
        assert!(store.with_active_pgs(50_000, 0, |_| ()).is_some());
        decoder.reset();
        store.drop_unclosed_pgs_on_seek(session);
        assert_eq!(store.with_active_pgs(50_000, 0, |_| ()), None);

        // PGS cache is bounded to MAX_CACHED_PGS_CUES.
        for i in 0..(MAX_CACHED_PGS_CUES as u64 + 10) {
            let start = 100_000 + i * 5_000;
            store.apply_embedded_pgs_events(
                session,
                5,
                vec![
                    PgsStreamEvent::Open(pgs_cue(start, u64::MAX, 255)),
                    PgsStreamEvent::CloseAt(start + 2_000),
                ],
            );
        }
        assert!(store.lock().embedded.get(&5).unwrap().pgs.len() <= MAX_CACHED_PGS_CUES);
    }

    #[test]
    fn backward_seek_redecoding_a_cached_pgs_cue_closes_it_again() {
        let store = SubtitleStore::new();
        let session = store.begin_session();
        store.select_embedded_stream(5);
        for (start, end) in [(1_000, 2_000), (5_000, 6_000)] {
            store.apply_embedded_pgs_events(
                session,
                5,
                vec![
                    PgsStreamEvent::Open(pgs_cue(start, u64::MAX, 255)),
                    PgsStreamEvent::CloseAt(end),
                ],
            );
        }

        // Seeking back re-demuxes the first cue's opening and clearing display sets.
        store.drop_unclosed_pgs_on_seek(session);
        store.apply_embedded_pgs_events(
            session,
            5,
            vec![PgsStreamEvent::Open(pgs_cue(1_000, u64::MAX, 255))],
        );
        store.apply_embedded_pgs_events(session, 5, vec![PgsStreamEvent::CloseAt(2_000)]);

        assert_eq!(store.with_active_pgs(1_500, 0, |p| p.end_ms), Some(2_000));
        assert_eq!(store.with_active_pgs(3_000, 0, |_| ()), None);
        assert_eq!(store.with_active_pgs(5_500, 0, |p| p.end_ms), Some(6_000));
    }

    #[test]
    fn set_external_covers_ass_and_pgs_and_clear_session_empties_everything() {
        let store = SubtitleStore::new();
        let ass = parse_ass(
            "[Events]\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n\
             Dialogue: 0,0:00:01.00,0:00:03.00,Default,,0,0,0,,Sync ASS\n",
        );
        assert_eq!(SubtitleData::Ass(ass.clone()).cue_count(), 1);
        store.set_external(SubtitleData::Ass(ass));
        assert_eq!(store.active_text(2_000, 0).as_deref(), Some("Sync ASS"));
        assert_eq!(
            store.with_active_ass_event(2_000, 0, |e, _| e.text.clone()),
            Some("Sync ASS".to_string())
        );

        let pgs = vec![pgs_cue(1_000, 3_000, 200)];
        assert_eq!(SubtitleData::Pgs(pgs.clone()).cue_count(), 1);
        store.set_external(SubtitleData::Pgs(pgs));
        assert_eq!(store.with_active_pgs(2_000, 0, |p| p.rgba[0]), Some(200));

        store.clear_session();
        assert_eq!(store.with_active_pgs(2_000, 0, |_| ()), None);
        assert_eq!(store.active_text(2_000, 0), None);
    }
}
