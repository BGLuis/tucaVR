use crate::fake::record;

pub struct ThumbnailImage {
    pub rgba: Vec<u8>,
    pub width: u32,
    pub height: u32,
}

pub struct ThumbnailStrip {
    pub rgba: Vec<u8>,
    pub count: usize,
    pub width: u32,
    pub height: u32,
}

pub const SESSION_ID: u64 = 77;

pub fn cancel_strip_generation() {
    record("strip.cancel()".to_string());
}

pub fn cancel_thumbnail_generation(token: u64) {
    record(format!("thumbnail.cancel({token})"));
}

pub fn open_session(path: &str, cancel_token: u64) -> Option<u64> {
    record(format!("thumbnail.open({path},{cancel_token})"));
    (!path.contains("fail")).then_some(SESSION_ID)
}

pub fn session_metadata_wire(id: u64) -> Option<String> {
    (id == SESSION_ID).then(|| "F\tsession".to_string())
}

pub fn close_session(id: u64) {
    record(format!("thumbnail.close({id})"));
}

pub fn decode_session(id: u64, max_width: u32, max_height: u32) -> Option<ThumbnailImage> {
    record(format!("thumbnail.decode({id},{max_width},{max_height})"));
    (id == SESSION_ID).then(|| ThumbnailImage {
        rgba: (0..8).collect(),
        width: 2,
        height: 1,
    })
}

pub fn generate_strip(
    path: &str,
    interval_secs: f64,
    max_width: u32,
    max_height: u32,
) -> Option<ThumbnailStrip> {
    record(format!(
        "strip.generate({path},{interval_secs},{max_width},{max_height})"
    ));
    (!path.contains("fail")).then(|| ThumbnailStrip {
        rgba: (0..24).collect(),
        count: 3,
        width: 2,
        height: 1,
    })
}
