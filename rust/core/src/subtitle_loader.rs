// subtitle_loader.rs
//
// Carregamento e gerenciamento de legendas externas e embutidas na camada core.
// Integra detecção de encoding (chardetng) e parsers SRT/WebVTT da crate media-logic.

use crate::demuxer::Demuxer;
use ffmpeg_next as ffmpeg;
use media_logic::subtitle::{
    detect_and_decode, parse_srt, parse_vtt, sanitize_subtitle_text, SubtitleEntry,
};
use media_logic::subtitle_ass::{parse_ass, AssStreamParser, MkvAssPacket};
use media_logic::subtitle_pgs::{parse_pgs_sup, PgsPacket, PgsStreamDecoder, PgsStreamEvent};
use media_logic::subtitle_store::{SubtitleData, SubtitleStore};
use media_logic::track_info::parse_subtitle_file_suffix;
use std::collections::VecDeque;
use std::path::Path;

pub type LoadedSubtitle = SubtitleData;

/// Raw PGS packets kept per unselected PGS stream so switching to that track
/// mid-playback replays the most recent display sets without re-reading the file.
const MAX_PENDING_PGS_PACKETS: usize = 32;

#[derive(Debug, Clone)]
pub struct SubtitleTrackInfo {
    pub title: String,
    pub language: String,
    pub is_external: bool,
    pub source_path: Option<String>,
    pub stream_index: Option<usize>,
}

/// Carrega e analisa um arquivo de legenda externo (.srt, .vtt, .ass, .ssa ou .sup) a partir de um caminho
/// local ou remoto suportado.
pub fn load_subtitle_from_path(path: &str) -> Result<LoadedSubtitle, String> {
    let bytes = read_file_bytes(path)?;
    if bytes.is_empty() {
        return Ok(LoadedSubtitle::Text(Vec::new()));
    }

    let lower = path.to_lowercase();
    if lower.ends_with(".sup") {
        let pgs = parse_pgs_sup(&bytes);
        return Ok(LoadedSubtitle::Pgs(pgs));
    }

    let decoded_text = detect_and_decode(&bytes);

    // Identifica formato por extensão ou conteúdo inicial.
    if lower.ends_with(".ass")
        || lower.ends_with(".ssa")
        || decoded_text.trim_start().starts_with("[Script Info]")
    {
        let ass = parse_ass(&decoded_text);
        Ok(LoadedSubtitle::Ass(ass))
    } else if lower.ends_with(".vtt") || decoded_text.trim_start().starts_with("WEBVTT") {
        Ok(LoadedSubtitle::Text(parse_vtt(&decoded_text)))
    } else {
        Ok(LoadedSubtitle::Text(parse_srt(&decoded_text)))
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum EmbeddedKind {
    Text,
    MovText,
    Ass,
    Pgs,
}

/// Inline decoder for one embedded container subtitle stream, driven directly by
/// `PlaybackController`'s main `demux_thread` as packets are read for playback (#306).
///
/// Decoding subtitle packets from the single playback demuxer avoids opening a second
/// network connection or linearly scanning the whole file, and delivers cues at the
/// current playback timestamp immediately after resume or seek.
///
/// Only packets from the keyframe a seek or resume lands on onwards are decoded, so a
/// cue whose packet precedes that keyframe (one already on screen at the target time)
/// is not shown; display resumes with the next cue.
pub struct InlineSubtitleDecoder {
    stream_index: usize,
    codec_name: &'static str,
    kind: EmbeddedKind,
    tb_num: f64,
    tb_den: f64,
    ass_parser: Option<AssStreamParser>,
    pgs_decoder: Option<PgsStreamDecoder>,
    pending_pgs: VecDeque<PgsPacket>,
    next_index: u32,
    cues_decoded: usize,
    logged_first_cue: bool,
}

impl InlineSubtitleDecoder {
    /// Builds inline decoders for every supported subtitle stream declared in the
    /// already-open playback `demuxer` (zero extra I/O).
    pub fn from_demuxer(demuxer: &Demuxer, store: &SubtitleStore, session_gen: u64) -> Vec<Self> {
        let mut decoders = Vec::new();
        for &stream_index in &demuxer.subtitle_streams {
            let Some(stream) = demuxer.input_context.stream(stream_index) else {
                continue;
            };
            let params = stream.parameters();
            let tb = stream.time_base();
            let codec_id = params.id();
            let codec_name = codec_id.name();

            let kind = match codec_id {
                ffmpeg::codec::Id::SUBRIP | ffmpeg::codec::Id::TEXT | ffmpeg::codec::Id::WEBVTT => {
                    EmbeddedKind::Text
                }
                ffmpeg::codec::Id::MOV_TEXT => EmbeddedKind::MovText,
                ffmpeg::codec::Id::ASS | ffmpeg::codec::Id::SSA => EmbeddedKind::Ass,
                ffmpeg::codec::Id::HDMV_PGS_SUBTITLE => EmbeddedKind::Pgs,
                _ => {
                    crate::log_info!(
                        "subtitle_stream: skipping unsupported stream={stream_index} codec={codec_name}"
                    );
                    continue;
                }
            };

            let extradata = unsafe {
                let p = params.as_ptr();
                if p.is_null() || (*p).extradata.is_null() || (*p).extradata_size <= 0 {
                    String::new()
                } else {
                    let slice =
                        std::slice::from_raw_parts((*p).extradata, (*p).extradata_size as usize);
                    String::from_utf8_lossy(slice).into_owned()
                }
            };

            let mut cues_decoded = 0usize;
            let ass_parser = if kind == EmbeddedKind::Ass {
                let mut parser = AssStreamParser::from_header(&extradata);
                let initial_events = parser.take_initial_events();
                cues_decoded = initial_events.len();
                store.init_embedded_ass(
                    session_gen,
                    stream_index,
                    parser.script_info().clone(),
                    parser.styles().to_vec(),
                    initial_events,
                );
                Some(parser)
            } else {
                None
            };

            decoders.push(Self {
                stream_index,
                codec_name,
                kind,
                tb_num: tb.numerator() as f64,
                tb_den: tb.denominator() as f64,
                ass_parser,
                pgs_decoder: (kind == EmbeddedKind::Pgs).then(PgsStreamDecoder::new),
                pending_pgs: VecDeque::new(),
                next_index: 1,
                cues_decoded,
                logged_first_cue: false,
            });
        }
        decoders
    }

    pub fn stream_index(&self) -> usize {
        self.stream_index
    }

    fn to_ms(&self, ts: i64) -> u64 {
        if self.tb_den <= 0.0 {
            return 0;
        }
        ((ts as f64) * self.tb_num / self.tb_den * 1000.0).max(0.0) as u64
    }

    /// Resets stateful bitmap decoding across seeks or EOF loops so pre-seek
    /// palettes/objects cannot corrupt the new position.
    pub fn on_seek(&mut self) {
        if let Some(decoder) = self.pgs_decoder.as_mut() {
            decoder.reset();
        }
        self.pending_pgs.clear();
    }

    /// Decodes one container packet from `demux_thread` and publishes it into `store`.
    pub fn decode_packet(
        &mut self,
        packet: &ffmpeg::Packet,
        store: &SubtitleStore,
        session_gen: u64,
    ) {
        let Some(data) = packet.data() else { return };
        let start_ms = self.to_ms(packet.pts().unwrap_or(0));
        let dur = packet.duration();
        let end_ms = if dur > 0 {
            start_ms + self.to_ms(dur)
        } else {
            start_ms + 4000
        };

        match self.kind {
            EmbeddedKind::Ass => {
                let pkt = MkvAssPacket {
                    start_ms,
                    end_ms,
                    body: String::from_utf8_lossy(data)
                        .trim_end_matches('\0')
                        .to_string(),
                };
                if let Some(ev) = self.ass_parser.as_ref().and_then(|p| p.parse_packet(&pkt)) {
                    if store.push_embedded_ass(session_gen, self.stream_index, ev) {
                        self.record_decoded_cues(1, start_ms);
                    }
                }
            }
            EmbeddedKind::Pgs => {
                let pkt = PgsPacket {
                    pts_ms: start_ms,
                    data: data.to_vec(),
                };
                if store.is_embedded_stream_selected(self.stream_index) {
                    self.flush_pending_pgs_inner(store, session_gen);
                    self.decode_pgs_packet(&pkt, store, session_gen);
                } else {
                    if self.pending_pgs.len() >= MAX_PENDING_PGS_PACKETS {
                        self.pending_pgs.pop_front();
                    }
                    self.pending_pgs.push_back(pkt);
                }
            }
            EmbeddedKind::Text | EmbeddedKind::MovText => {
                // MOV_TEXT (tx3g) prefixes UTF-8 text with a big-endian u16 length followed by style boxes.
                let text_bytes: &[u8] = if self.kind == EmbeddedKind::MovText {
                    if data.len() >= 2 {
                        let n = u16::from_be_bytes([data[0], data[1]]) as usize;
                        &data[2..(2 + n).min(data.len())]
                    } else {
                        &[]
                    }
                } else {
                    data
                };
                let raw = String::from_utf8_lossy(text_bytes);
                let text = sanitize_subtitle_text(
                    raw.trim_matches(|c| c == '\0' || c == '\n' || c == '\r'),
                );
                if !text.is_empty() && end_ms >= start_ms {
                    let entry = SubtitleEntry {
                        index: self.next_index,
                        start_ms,
                        end_ms,
                        text,
                    };
                    self.next_index += 1;
                    if store.push_embedded_text(session_gen, self.stream_index, entry) {
                        self.record_decoded_cues(1, start_ms);
                    }
                }
            }
        }
    }

    /// Replays buffered raw PGS packets when the user switches onto this stream
    /// while playback is paused (demux thread waiting in `GateState::Wait`).
    pub fn flush_pending_pgs_if_selected(&mut self, store: &SubtitleStore, session_gen: u64) {
        if self.kind == EmbeddedKind::Pgs
            && !self.pending_pgs.is_empty()
            && store.is_embedded_stream_selected(self.stream_index)
        {
            self.flush_pending_pgs_inner(store, session_gen);
        }
    }

    fn flush_pending_pgs_inner(&mut self, store: &SubtitleStore, session_gen: u64) {
        while let Some(pkt) = self.pending_pgs.pop_front() {
            self.decode_pgs_packet(&pkt, store, session_gen);
        }
    }

    fn decode_pgs_packet(&mut self, pkt: &PgsPacket, store: &SubtitleStore, session_gen: u64) {
        let Some(decoder) = self.pgs_decoder.as_mut() else {
            return;
        };
        let mut events = Vec::new();
        decoder.push_packet_events(pkt, &mut events);
        if events.is_empty() {
            return;
        }
        let opened = events
            .iter()
            .filter(|e| matches!(e, PgsStreamEvent::Open(_)))
            .count();
        if store.apply_embedded_pgs_events(session_gen, self.stream_index, events) && opened > 0 {
            self.record_decoded_cues(opened, pkt.pts_ms);
        }
    }

    fn record_decoded_cues(&mut self, count: usize, pts_ms: u64) {
        self.cues_decoded += count;
        if !self.logged_first_cue {
            self.logged_first_cue = true;
            crate::log_info!(
                "subtitle_stream: first cue stream={} codec={} pts={}ms",
                self.stream_index,
                self.codec_name,
                pts_ms
            );
        }
    }

    pub fn log_summary(&self) {
        if self.cues_decoded > 0 {
            crate::log_info!(
                "subtitle_stream: summary stream={} codec={} cues={}",
                self.stream_index,
                self.codec_name,
                self.cues_decoded
            );
        }
    }
}

/// Lê o conteúdo bruto de um arquivo local ou remoto.
fn read_file_bytes(path: &str) -> Result<Vec<u8>, String> {
    use protocols::prefetch::RangeSource;

    if path.starts_with("http://") || path.starts_with("https://") {
        let mut source = protocols::http::HttpsRangeSource::new(path)
            .map_err(|e| format!("HTTP fetch error: {e}"))?;
        let size = source.len().unwrap_or(0);
        if size > 10 * 1024 * 1024 {
            return Err("Subtitle file too large (>10MB)".into());
        }
        let mut buf = vec![0u8; size as usize];
        source.read_range(0, &mut buf).map_err(|e| e.to_string())?;
        Ok(buf)
    } else if let Some(target) = protocols::smb::SmbTarget::from_internal(path) {
        let mut source = protocols::smb::SmbFileSource::open(&target)
            .map_err(|e| format!("SMB open error: {e}"))?;
        let size = source.len().unwrap_or(0);
        if size > 10 * 1024 * 1024 {
            return Err("Subtitle file too large (>10MB)".into());
        }
        let mut buf = vec![0u8; size as usize];
        source.read_range(0, &mut buf).map_err(|e| e.to_string())?;
        Ok(buf)
    } else if let Some(target) = protocols::sftp::SftpTarget::from_internal(path) {
        let mut source = protocols::sftp::SftpFileSource::open(&target)
            .map_err(|e| format!("SFTP open error: {e}"))?;
        let size = source.len().unwrap_or(0);
        if size > 10 * 1024 * 1024 {
            return Err("Subtitle file too large (>10MB)".into());
        }
        let mut buf = vec![0u8; size as usize];
        source.read_range(0, &mut buf).map_err(|e| e.to_string())?;
        Ok(buf)
    } else if let Some(target) = protocols::nfs::NfsTarget::from_internal(path) {
        let mut source = protocols::nfs::NfsFileSource::open(&target)
            .map_err(|e| format!("NFS open error: {e}"))?;
        let size = source.len().unwrap_or(0);
        if size > 10 * 1024 * 1024 {
            return Err("Subtitle file too large (>10MB)".into());
        }
        let mut buf = vec![0u8; size as usize];
        source.read_range(0, &mut buf).map_err(|e| e.to_string())?;
        Ok(buf)
    } else {
        // Arquivo local no sistema de arquivos
        std::fs::read(path).map_err(|e| format!("Erro ao ler arquivo local {path}: {e}"))
    }
}

/// Tenta encontrar arquivos de legendas sidecar associados a um arquivo de vídeo.
/// Ex: para `/path/to/movie.mp4`, busca `/path/to/movie.srt`, `/path/to/movie.vtt`, etc.
pub fn probe_sidecar_subtitles(video_path: &str) -> Vec<SubtitleTrackInfo> {
    let mut results = Vec::new();

    // Se for arquivo local
    let p = Path::new(video_path);
    if let (Some(parent), Some(stem)) = (p.parent(), p.file_stem()) {
        let stem_str = stem.to_string_lossy();
        let candidate_extensions = &[
            "srt",
            "vtt",
            "ass",
            "ssa",
            "sup",
            "pt-BR.srt",
            "pt-PT.srt",
            "pt.srt",
            "en.srt",
            "en-US.srt",
            "en-GB.srt",
            "es.srt",
            "es-MX.srt",
            "es-ES.srt",
            "fr.srt",
            "de.srt",
            "ja.srt",
            "pt-BR.ass",
            "pt-PT.ass",
            "en.ass",
            "pt-BR.sup",
            "pt-PT.sup",
            "en.sup",
        ];

        let mut discovered = Vec::new();
        if let Ok(entries) = std::fs::read_dir(parent) {
            for entry in entries.flatten() {
                let name = entry.file_name().to_string_lossy().to_string();
                if name.starts_with(&format!("{stem_str}.")) && entry.path().is_file() {
                    if let Some(ext) = Path::new(&name).extension().and_then(|e| e.to_str()) {
                        let lower = ext.to_ascii_lowercase();
                        if matches!(lower.as_str(), "srt" | "vtt" | "ass" | "ssa" | "sup") {
                            discovered.push((name, entry.path().to_string_lossy().to_string()));
                        }
                    }
                }
            }
        }

        discovered.sort_by(|a, b| a.0.cmp(&b.0));

        if discovered.is_empty() {
            for ext in candidate_extensions {
                let candidate_name = format!("{stem_str}.{ext}");
                let candidate_path = parent.join(&candidate_name);
                if candidate_path.exists() && candidate_path.is_file() {
                    discovered.push((candidate_name, candidate_path.to_string_lossy().to_string()));
                }
            }
        }

        for (candidate_name, candidate_str) in discovered {
            let lang = parse_subtitle_file_suffix(&candidate_name)
                .map(|info| info.tag)
                .unwrap_or_default();

            results.push(SubtitleTrackInfo {
                title: candidate_name,
                language: lang,
                is_external: true,
                source_path: Some(candidate_str),
                stream_index: None,
            });
        }
    }

    results
}
