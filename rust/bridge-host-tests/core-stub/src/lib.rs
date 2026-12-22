//! Host stand-in for the `core` crate: the part of its API the bridge uses, recording every call
//! that changes state. Signatures mirror `rust/core` by hand: only a drift that the bridge
//! sources cannot compile with is caught here.
//!
//! The source path chooses the behaviour (see `playback::PlaybackController::load_at`).

pub mod fake;

pub mod decoder {
    pub fn set_video_decoders(wire: &str) {
        crate::fake::record(format!("decoder.set_video_decoders({wire})"));
    }
}

pub mod log {
    use std::sync::RwLock;

    type ErrorCallback = Box<dyn Fn(String) + Send + Sync>;
    static ERROR_CALLBACK: RwLock<Option<ErrorCallback>> = RwLock::new(None);
    static SESSION_ID: RwLock<Option<String>> = RwLock::new(None);

    pub fn set_error_callback<F: Fn(String) + Send + Sync + 'static>(cb: F) {
        *ERROR_CALLBACK.write().unwrap() = Some(Box::new(cb));
    }

    pub fn report_playback_error(msg: String) {
        if let Some(cb) = ERROR_CALLBACK.read().unwrap().as_ref() {
            cb(msg);
        }
    }

    pub fn set_session_id(id: Option<String>) {
        *SESSION_ID.write().unwrap() = id.filter(|s| !s.trim().is_empty());
    }

    pub fn get_session_id() -> Option<String> {
        SESSION_ID.read().unwrap().clone()
    }

    pub fn log_android(level: i32, msg: &str) {
        crate::fake::record_log(level, msg);
    }
}

pub mod metadata {
    use media_logic::metadata_wire::MediaMetadata;

    pub fn extract(path: &str) -> Result<MediaMetadata, String> {
        crate::fake::record(format!("metadata.extract({path})"));
        if path.contains("fail") {
            return Err("probe failed".to_string());
        }
        Ok(MediaMetadata {
            container: "matroska".to_string(),
            container_long: "Matroska".to_string(),
            duration_us: 5_000_000,
            bit_rate: 1_000,
            format3d_index: 1,
            detection_confidence: 2,
            tags: vec![("title".to_string(), "Clip".to_string())],
            tracks: Vec::new(),
        })
    }
}

pub mod playback;
pub mod subtitle_loader;
pub mod thumbnail;
