//! Drives the bridge through its C ABI, the way the C++ layer does, with `core` replaced by the
//! recording fake in `core-stub`. What it cannot cover is what the fake replaces: MediaCodec,
//! Oboe, FFmpeg and the XR runtime.

extern crate bridge_host;

mod contract;
mod downloads;
mod ffi;
mod handles;
mod harness;
mod http_server;
mod lut;
mod network;
mod playback;
mod settings;
mod subtitles;
mod telemetry;
mod thumbnails;
