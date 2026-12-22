use crate::fake::{record, wait_gate};
use crate::subtitle_loader::SubtitleTrackInfo;
use media_logic::color::TransferFunction;
use media_logic::format3d::ProjectionPose;
use media_logic::subtitle_ass::{AssColor, AssEvent, AssScriptInfo, AssSpan, AssStyle};
use media_logic::subtitle_pgs::PgsSubtitle;
use media_logic::track_info::AudioTrackInfo;
use std::os::raw::c_void;
use std::sync::atomic::{AtomicI32, AtomicU64};

pub static DEMUX_THREAD_TID: AtomicI32 = AtomicI32::new(0);
pub static VIDEO_THREAD_TID: AtomicI32 = AtomicI32::new(0);
pub static AUDIO_THREAD_TID: AtomicI32 = AtomicI32::new(0);
pub static DEVICE_TOTAL_MEMORY_BYTES: AtomicU64 = AtomicU64::new(0);

pub fn live_playback_sessions() -> usize {
    3
}

pub struct PlaybackController {
    name: &'static str,
    path: Option<String>,
    is_playing: bool,
    needs_reload: bool,
    speed: f32,
    audio_track: usize,
    subtitle_track: i32,
    subtitle_offset_ms: i64,
    audio_tracks: Vec<AudioTrackInfo>,
    subtitle_tracks: Vec<SubtitleTrackInfo>,
}

/// Counters report a different number each, and 0 without a loaded source, so a getter wired to
/// the wrong counter cannot pass.
macro_rules! counters {
    ($($name:ident: $ty:ty = $value:expr;)*) => {
        $(pub fn $name(&self) -> $ty {
            if self.path.is_some() { $value } else { <$ty>::default() }
        })*
    };
}

impl PlaybackController {
    pub fn new() -> Self {
        Self::named("primary")
    }

    pub fn new_secondary() -> Self {
        Self::named("secondary")
    }

    fn named(name: &'static str) -> Self {
        Self {
            name,
            path: None,
            is_playing: false,
            needs_reload: false,
            speed: 1.0,
            audio_track: 0,
            subtitle_track: -1,
            subtitle_offset_ms: 0,
            audio_tracks: vec![AudioTrackInfo {
                index: 0,
                codec: "aac".to_string(),
                language: "por".to_string(),
                title: "Main\tmix".to_string(),
                channels: 2,
                sample_rate: 48_000,
            }],
            subtitle_tracks: vec![
                SubtitleTrackInfo {
                    title: "Full\ttext".to_string(),
                    language: "eng".to_string(),
                    is_external: false,
                },
                SubtitleTrackInfo {
                    title: "Forced".to_string(),
                    language: "por".to_string(),
                    is_external: true,
                },
            ],
        }
    }

    fn record(&self, call: impl std::fmt::Display) {
        record(format!("{}.{call}", self.name));
    }

    fn source_has(&self, marker: &str) -> bool {
        self.path.as_deref().is_some_and(|p| p.contains(marker))
    }

    /// Path markers: `gate` blocks while the gate is closed (`held` does so in `stop`), `fail`
    /// fails, `fatal` loads but leaves the session needing a reload, which `stuck` makes fail.
    /// `sbs`, `pose`, `24fps`, `hdr`, `pgs` and `ass` set what the loaded source reports.
    pub fn load_at(
        &mut self,
        path: &str,
        start_time: f64,
    ) -> Result<(), Box<dyn std::error::Error>> {
        self.record(format_args!("load_at({path},{start_time})"));
        if path.contains("gate") {
            wait_gate();
        }
        if path.contains("fail") {
            return Err("open failed".into());
        }
        self.path = Some(path.to_string());
        self.needs_reload = path.contains("fatal");
        self.is_playing = !self.needs_reload;
        Ok(())
    }

    pub fn stop(&mut self) {
        self.record("stop()");
        if self.source_has("held") {
            wait_gate();
        }
        self.path = None;
        self.is_playing = false;
        self.needs_reload = false;
    }

    pub fn seek(&mut self, position_sec: f64) -> Result<(), String> {
        self.record(format_args!("seek({position_sec})"));
        if position_sec < 0.0 {
            return Err("seek failed".to_string());
        }
        Ok(())
    }

    pub fn needs_reload(&self) -> bool {
        self.needs_reload
    }

    pub fn reload_stopped(&mut self) -> Result<(), String> {
        self.record("reload_stopped()");
        if self.source_has("stuck") {
            return Err("reload failed".to_string());
        }
        self.needs_reload = false;
        self.is_playing = true;
        Ok(())
    }

    pub fn toggle_play_pause(&mut self) {
        self.record("toggle_play_pause()");
        self.is_playing = !self.is_playing;
    }

    pub fn is_playing(&self) -> bool {
        self.is_playing
    }

    pub fn on_focus_lost(&mut self) {
        self.record("on_focus_lost()");
    }

    pub fn on_focus_gained(&mut self) {
        self.record("on_focus_gained()");
    }

    pub fn set_volume(&mut self, volume: f32) {
        self.record(format_args!("set_volume({volume})"));
    }

    pub fn set_speed(&mut self, speed: f32) {
        self.record(format_args!("set_speed({speed})"));
        self.speed = speed;
    }

    pub fn get_speed(&self) -> f32 {
        self.speed
    }

    pub fn audio_track_count(&self) -> usize {
        self.audio_tracks.len()
    }

    pub fn get_available_audio_tracks(&self) -> &[AudioTrackInfo] {
        &self.audio_tracks
    }

    pub fn audio_track_index(&self) -> usize {
        self.audio_track
    }

    pub fn select_audio_track(&mut self, ordinal: usize) {
        self.record(format_args!("select_audio_track({ordinal})"));
        self.audio_track = ordinal;
    }

    pub fn cycle_audio_track(&mut self) {
        self.record("cycle_audio_track()");
    }

    pub fn request_audio_reopen(&self) {
        self.record("request_audio_reopen()");
    }

    pub fn get_current_frame(&self) -> *mut c_void {
        let address: usize = match (&self.path, self.name) {
            (None, _) => 0,
            (_, "primary") => 0x1000,
            _ => 0x2000,
        };
        address as *mut c_void
    }

    pub fn get_current_frame_with_crop(&self) -> (*mut c_void, u64) {
        (self.get_current_frame(), 0x0001_0002_0003_0004)
    }

    counters! {
        get_frames_decoded_count: u64 = 101;
        get_frames_output_count: u64 = 102;
        get_frames_dropped_count: u64 = 103;
        get_video_queue_depth: u32 = 104;
        get_video_presentation_pending: u32 = 105;
        get_audio_queue_depth: u32 = 106;
        get_buffered_ahead_sec: f32 = 107.5;
        get_decode_error_count: u64 = 108;
        get_demux_corrupt_packet_count: u64 = 109;
        get_network_bytes_read: u64 = 110;
        get_network_last_block_fetch_ms: f32 = 111.5;
        get_network_last_block_mibs: f32 = 112.5;
        get_network_blocks_fetched: u64 = 113;
        get_network_blocks_discarded: u64 = 114;
        get_network_fetch_failures: u64 = 115;
        get_network_sequential_streak: u32 = 116;
        get_network_throttled: u32 = 117;
        get_last_seek_latency_ms: u32 = 118;
        get_load_phase_demux_open_ms: u32 = 119;
        get_load_phase_decoder_ready_ms: u32 = 120;
        get_load_phase_audio_ready_ms: u32 = 121;
        get_last_av_drift_ms: f32 = 122.5;
        get_audio_underrun_count: u64 = 123;
    }

    pub fn get_progress(&self) -> (f64, f64) {
        match (&self.path, self.name) {
            (None, _) => (0.0, 0.0),
            (_, "primary") => (10.0, 100.0),
            _ => (20.0, 200.0),
        }
    }

    pub fn detected_screen_mode(&self) -> u32 {
        self.source_has("sbs") as u32
    }

    pub fn initial_pose(&self) -> Option<ProjectionPose> {
        self.source_has("pose").then_some(ProjectionPose {
            yaw: 0.5,
            pitch: 0.25,
            roll: 0.125,
        })
    }

    pub fn video_sar(&self) -> (u32, u32) {
        match (&self.path, self.name) {
            (None, _) => (1, 1),
            (_, "primary") => (4, 3),
            _ => (16, 11),
        }
    }

    pub fn hdr_transfer(&self) -> TransferFunction {
        match (self.source_has("hdr"), self.name) {
            (false, _) => TransferFunction::Sdr,
            (_, "primary") => TransferFunction::Pq,
            _ => TransferFunction::Hlg,
        }
    }

    pub fn video_fps(&self) -> f32 {
        if self.source_has("24fps") {
            24.0
        } else {
            30.0
        }
    }

    pub fn set_subtitle_track(&mut self, track: i32) {
        self.record(format_args!("set_subtitle_track({track})"));
        self.subtitle_track = track;
    }

    pub fn get_subtitle_track(&self) -> i32 {
        self.subtitle_track
    }

    pub fn set_subtitle_offset_ms(&mut self, offset_ms: i64) {
        self.record(format_args!("set_subtitle_offset_ms({offset_ms})"));
        self.subtitle_offset_ms = offset_ms;
    }

    pub fn get_subtitle_offset_ms(&self) -> i64 {
        self.subtitle_offset_ms
    }

    pub fn get_subtitle_track_count(&self) -> usize {
        self.subtitle_tracks.len()
    }

    pub fn get_subtitle_track_info(&self, index: usize) -> Option<&SubtitleTrackInfo> {
        self.subtitle_tracks.get(index)
    }

    pub fn load_external_subtitle(&mut self, path: &str) -> Result<u32, String> {
        self.record(format_args!("load_external_subtitle({path})"));
        if path.contains("fail") {
            return Err("bad subtitle".to_string());
        }
        Ok(2)
    }

    pub fn set_preferred_subtitle_language(&mut self, lang: &str) {
        self.record(format_args!("set_preferred_subtitle_language({lang})"));
    }

    pub fn get_active_subtitle_text(&self) -> Option<String> {
        self.path.as_ref().map(|_| "Hello subtitle".to_string())
    }

    pub fn with_active_pgs<R>(&self, f: impl FnOnce(&PgsSubtitle) -> R) -> Option<R> {
        self.source_has("pgs").then(|| {
            f(&PgsSubtitle {
                start_ms: 1_500,
                end_ms: 2_500,
                screen_width: 1920,
                screen_height: 1080,
                x: 11,
                y: 12,
                width: 2,
                height: 1,
                rgba: (1..=8).collect(),
            })
        })
    }

    pub fn with_active_ass_event<R>(
        &self,
        f: impl FnOnce(&AssEvent, &AssScriptInfo) -> R,
    ) -> Option<R> {
        self.source_has("ass").then(|| {
            let span = |text: &str, bold: bool, font_size: f32| AssSpan {
                text: text.to_string(),
                bold,
                italic: !bold,
                underline: false,
                colour: AssColor {
                    r: 1,
                    g: 2,
                    b: 3,
                    a: 4,
                },
                font_name: "Sans".to_string(),
                font_size,
            };
            f(
                &AssEvent {
                    layer: 0,
                    start_ms: 3_000,
                    end_ms: 4_000,
                    style_name: "Default".to_string(),
                    actor: String::new(),
                    effect: String::new(),
                    style: AssStyle::default(),
                    text: "Bold plain".to_string(),
                    spans: vec![span("Bold ", true, 30.0), span("plain", false, 20.0)],
                    pos: Some((12.0, 34.0)),
                    alignment: 8,
                    fade: None,
                },
                &AssScriptInfo::default(),
            )
        })
    }
}

impl Default for PlaybackController {
    fn default() -> Self {
        Self::new()
    }
}
