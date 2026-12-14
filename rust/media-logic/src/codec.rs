//! Mapeamento e especificações de codecs de vídeo para o Android MediaCodec.

pub const MIME_H264: &str = "video/avc";
pub const MIME_HEVC: &str = "video/hevc";
pub const MIME_VP9: &str = "video/x-vnd.on2.vp9";
pub const MIME_AV1: &str = "video/av01";

/// Propriedades de decodificação de um codec suportado pelo player.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct CodecInfo {
    pub mime: &'static str,
    /// Se true, o codec utiliza empacotamento NAL (avcC/hvcC) e requer
    /// conversão para Annex-B antes de submeter ao MediaCodec.
    /// Se false (VP9 e AV1), os pacotes já vêm no formato bruto aceito pelo MediaCodec.
    pub is_nal_based: bool,
}

/// Mapeia um identificador de codec de vídeo (nome ou MIME) para as propriedades
/// correspondentes do MediaCodec.
pub fn mime_for_codec_name(name: &str) -> Result<CodecInfo, String> {
    let clean = name.trim().to_ascii_lowercase();
    match clean.as_str() {
        "h264" | "avc" | "video/avc" => Ok(CodecInfo {
            mime: MIME_H264,
            is_nal_based: true,
        }),
        "hevc" | "h265" | "video/hevc" => Ok(CodecInfo {
            mime: MIME_HEVC,
            is_nal_based: true,
        }),
        "vp9" | "vp09" | "video/x-vnd.on2.vp9" => Ok(CodecInfo {
            mime: MIME_VP9,
            is_nal_based: false,
        }),
        "av1" | "av01" | "video/av01" => Ok(CodecInfo {
            mime: MIME_AV1,
            is_nal_based: false,
        }),
        other => Err(format!(
            "Unsupported video codec: {} (H.264/H.265/VP9/AV1 sao suportados)",
            other
        )),
    }
}

/// A value of a `MediaFormat` key, so the key list can be built and tested off-device.
#[derive(Debug, Clone, Copy, PartialEq)]
pub enum FormatValue {
    I32(i32),
    F32(f32),
}

/// Decoder input buffer size for the largest dimension the decoder may receive, sized for 4K/8K
/// so a large access unit is not truncated into a buffer sized for 1080p (F3, T1.1).
fn max_input_size(max_dim: u32) -> i32 {
    if max_dim >= 7000 {
        4 * 1024 * 1024
    } else if max_dim >= 3800 {
        2 * 1024 * 1024
    } else {
        1024 * 1024
    }
}

/// `KEY_OPERATING_RATE` for a stream at `fps` played at `speed`, or `None` when the frame rate is
/// unknown (Media3 leaves the key unset in that case too).
pub fn operating_rate(fps: f32, speed: f32) -> Option<f32> {
    (fps.is_finite() && fps > 0.0 && speed.is_finite() && speed > 0.0).then_some(fps * speed)
}

/// A rendition an HLS/DASH stream may switch to mid-stream, as its playlist declares it.
#[derive(Debug, Clone, Default, PartialEq)]
pub struct StreamVariant {
    pub resolution: Option<(u32, u32)>,
    pub frame_rate: Option<f32>,
    /// RFC 6381 `CODECS` string, e.g. `avc1.640028,mp4a.40.2`.
    pub codecs: Option<String>,
}

/// MediaCodec MIME of one RFC 6381 codecs entry, or `None` for audio and unknown entries.
/// Dolby Vision entries map to the base-layer codec ffmpeg demuxes them as, which is the decoder
/// this player opens for them.
fn mime_for_rfc6381(entry: &str) -> Option<&'static str> {
    let fourcc = entry.trim().split('.').next()?.to_ascii_lowercase();
    match fourcc.as_str() {
        "avc1" | "avc3" | "dva1" | "dvav" => Some(MIME_H264),
        "hvc1" | "hev1" | "dvh1" | "dvhe" => Some(MIME_HEVC),
        "vp09" => Some(MIME_VP9),
        "av01" | "dav1" => Some(MIME_AV1),
        "vp08" => Some("video/x-vnd.on2.vp8"),
        _ => None,
    }
}

/// Whether a decoder of `mime` can take this variant. Media3 only sizes the decoder for streams
/// it can reuse the codec for, so a ladder that mixes codecs does not ask an AVC decoder for an
/// 8K HEVC rung it may refuse to configure. A variant without a known video codec counts.
fn decodable_by(variant: &StreamVariant, mime: &str) -> bool {
    let Some(codecs) = &variant.codecs else {
        return true;
    };
    let mut video = codecs.split(',').filter_map(mime_for_rfc6381).peekable();
    video.peek().is_none() || video.any(|m| m == mime)
}

/// The highest frame rate among the current stream (`fps`, 0 when unknown) and the variants of
/// `mime` it may switch to. Media3 clocks the decoder for it up front, so an adaptive switch to a
/// faster variant does not leave the decoder under-clocked.
pub fn max_frame_rate(mime: &str, fps: f32, variants: &[StreamVariant]) -> f32 {
    variants
        .iter()
        .filter(|v| decodable_by(v, mime))
        .filter_map(|v| v.frame_rate)
        .filter(|f| f.is_finite())
        .fold(fps, f32::max)
}

/// Size and rate keys of the `mime` video decoder's `configure` format.
///
/// `max-width` and `max-height` cover the largest of the stream and the variants of `mime`
/// (component-wise, as Media3 does) so a decoder with adaptive playback can switch without being
/// reconfigured, and `max-input-size` is sized for that largest resolution. `operating-rate` is
/// [`max_frame_rate`] times `speed`.
pub fn adaptive_format_keys(
    mime: &str,
    width: u32,
    height: u32,
    fps: f32,
    variants: &[StreamVariant],
    speed: f32,
) -> Vec<(&'static str, FormatValue)> {
    let (max_width, max_height) = variants
        .iter()
        .filter(|v| decodable_by(v, mime))
        .filter_map(|v| v.resolution)
        .fold((width, height), |(w, h), (vw, vh)| (w.max(vw), h.max(vh)));
    let mut keys = vec![
        ("width", FormatValue::I32(width as i32)),
        ("height", FormatValue::I32(height as i32)),
        ("max-width", FormatValue::I32(max_width as i32)),
        ("max-height", FormatValue::I32(max_height as i32)),
        (
            "max-input-size",
            FormatValue::I32(max_input_size(max_width.max(max_height))),
        ),
    ];
    if fps.is_finite() && fps > 0.0 {
        keys.push(("frame-rate", FormatValue::F32(fps)));
    }
    if let Some(rate) = operating_rate(max_frame_rate(mime, fps, variants), speed) {
        keys.push(("operating-rate", FormatValue::F32(rate)));
    }
    keys
}

/// One decoder of the device's `MediaCodecList`, as the Kotlin side reports it.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DecoderEntry {
    pub mime: String,
    pub name: String,
    pub hardware: bool,
}

/// Parses the decoder list sent from Kotlin: one `mime<TAB>name<TAB>hardware(0|1)` line per
/// decoder and MIME type, in `MediaCodecList` order. Malformed lines are skipped.
pub fn parse_decoder_list(wire: &str) -> Vec<DecoderEntry> {
    wire.lines()
        .filter_map(|line| {
            let mut fields = line.split('\t');
            let (mime, name, hardware) = (fields.next()?, fields.next()?, fields.next()?);
            // A NUL would make the name unusable as a C string for AMediaCodec_createCodecByName.
            if mime.is_empty() || name.is_empty() || name.contains('\0') {
                return None;
            }
            Some(DecoderEntry {
                mime: mime.to_ascii_lowercase(),
                name: name.to_string(),
                hardware: hardware == "1",
            })
        })
        .collect()
}

/// Names of the hardware decoders for `mime`, in list order, without duplicates. Software
/// decoders are never candidates: they cannot keep up with the 4K/8K content this player targets.
pub fn hardware_candidates<'a>(list: &'a [DecoderEntry], mime: &str) -> Vec<&'a str> {
    let mut names: Vec<&str> = Vec::new();
    for entry in list {
        if entry.hardware
            && entry.mime.eq_ignore_ascii_case(mime)
            && !names.contains(&entry.name.as_str())
        {
            names.push(&entry.name);
        }
    }
    names
}

/// Opens the first candidate `open` accepts, trying the next one when it fails (Media3's decoder
/// fallback). Returns the value and the index of the candidate that opened, or every failure.
pub fn open_with_fallback<T>(
    candidates: &[&str],
    mut open: impl FnMut(&str) -> Result<T, String>,
) -> Result<(T, usize), String> {
    let mut failures = Vec::new();
    for (index, name) in candidates.iter().enumerate() {
        match open(name) {
            Ok(value) => return Ok((value, index)),
            Err(e) => failures.push(format!("{name}: {e}")),
        }
    }
    if failures.is_empty() {
        Err("no decoder candidate".to_string())
    } else {
        Err(failures.join("; "))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn key<'a>(keys: &'a [(&'static str, FormatValue)], name: &str) -> Option<&'a FormatValue> {
        keys.iter().find(|(k, _)| *k == name).map(|(_, v)| v)
    }

    fn variant(w: u32, h: u32, fps: Option<f32>, codecs: Option<&str>) -> StreamVariant {
        StreamVariant {
            resolution: Some((w, h)),
            frame_rate: fps,
            codecs: codecs.map(str::to_string),
        }
    }

    #[test]
    fn adaptive_keys_cover_the_largest_variant() {
        let variants = [
            variant(1280, 720, None, None),
            variant(3840, 2160, None, None),
        ];
        let keys = adaptive_format_keys(MIME_H264, 1920, 1080, 30.0, &variants, 1.0);
        assert_eq!(key(&keys, "width"), Some(&FormatValue::I32(1920)));
        assert_eq!(key(&keys, "height"), Some(&FormatValue::I32(1080)));
        assert_eq!(key(&keys, "max-width"), Some(&FormatValue::I32(3840)));
        assert_eq!(key(&keys, "max-height"), Some(&FormatValue::I32(2160)));
        assert_eq!(key(&keys, "operating-rate"), Some(&FormatValue::F32(30.0)));
    }

    #[test]
    fn adaptive_keys_size_input_buffers_for_the_largest_variant() {
        let variants = [variant(3840, 2160, None, None)];
        let switching = adaptive_format_keys(MIME_H264, 1920, 1080, 30.0, &variants, 1.0);
        assert_eq!(
            key(&switching, "max-input-size"),
            Some(&FormatValue::I32(2 * 1024 * 1024))
        );
        let plain = adaptive_format_keys(MIME_H264, 1920, 1080, 30.0, &[], 1.0);
        assert_eq!(
            key(&plain, "max-input-size"),
            Some(&FormatValue::I32(1024 * 1024))
        );
        let eight_k = adaptive_format_keys(MIME_HEVC, 8192, 4096, 60.0, &[], 1.0);
        assert_eq!(
            key(&eight_k, "max-input-size"),
            Some(&FormatValue::I32(4 * 1024 * 1024))
        );
    }

    #[test]
    fn adaptive_keys_use_the_stream_size_for_plain_files() {
        let keys = adaptive_format_keys(MIME_HEVC, 3840, 2160, 60.0, &[], 1.0);
        assert_eq!(key(&keys, "max-width"), Some(&FormatValue::I32(3840)));
        assert_eq!(key(&keys, "max-height"), Some(&FormatValue::I32(2160)));
    }

    #[test]
    fn adaptive_keys_take_the_max_of_each_dimension() {
        let variants = [
            variant(1440, 1440, None, None),
            variant(2160, 1080, None, None),
        ];
        let keys = adaptive_format_keys(MIME_H264, 1920, 1080, 30.0, &variants, 1.0);
        assert_eq!(key(&keys, "max-width"), Some(&FormatValue::I32(2160)));
        assert_eq!(key(&keys, "max-height"), Some(&FormatValue::I32(1440)));
    }

    #[test]
    fn adaptive_keys_ignore_variants_of_another_codec() {
        let variants = [
            variant(1920, 1080, Some(30.0), Some("avc1.640028,mp4a.40.2")),
            variant(7680, 4320, Some(60.0), Some("hvc1.2.4.L183.B0,mp4a.40.2")),
            variant(2560, 1440, Some(30.0), Some("mp4a.40.2")),
            variant(3840, 2160, Some(60.0), Some("dvh1.05.06,ec-3")),
            variant(3840, 2160, Some(60.0), Some("vp08.00.41.08")),
        ];
        let keys = adaptive_format_keys(MIME_H264, 1280, 720, 30.0, &variants, 1.0);
        assert_eq!(key(&keys, "max-width"), Some(&FormatValue::I32(2560)));
        assert_eq!(key(&keys, "max-height"), Some(&FormatValue::I32(1440)));
        assert_eq!(key(&keys, "operating-rate"), Some(&FormatValue::F32(30.0)));
        let hevc = adaptive_format_keys(MIME_HEVC, 1920, 1080, 30.0, &variants, 1.0);
        assert_eq!(key(&hevc, "max-width"), Some(&FormatValue::I32(7680)));
        let dolby_vision = [variant(3840, 2160, None, Some("dvh1.05.06,ec-3"))];
        let hevc = adaptive_format_keys(MIME_HEVC, 1920, 1080, 30.0, &dolby_vision, 1.0);
        assert_eq!(key(&hevc, "max-width"), Some(&FormatValue::I32(3840)));
    }

    #[test]
    fn operating_rate_scales_with_speed() {
        let keys = adaptive_format_keys(MIME_H264, 1920, 1080, 30.0, &[], 2.0);
        assert_eq!(key(&keys, "frame-rate"), Some(&FormatValue::F32(30.0)));
        assert_eq!(key(&keys, "operating-rate"), Some(&FormatValue::F32(60.0)));
        assert_eq!(operating_rate(24.0, 0.5), Some(12.0));
    }

    #[test]
    fn operating_rate_follows_the_fastest_variant() {
        let variants = [
            variant(1920, 1080, Some(30.0), None),
            variant(3840, 2160, Some(60.0), None),
        ];
        let keys = adaptive_format_keys(MIME_H264, 1920, 1080, 30.0, &variants, 1.0);
        assert_eq!(key(&keys, "frame-rate"), Some(&FormatValue::F32(30.0)));
        assert_eq!(key(&keys, "operating-rate"), Some(&FormatValue::F32(60.0)));
        let unknown_stream_fps = [variant(1920, 1080, Some(25.0), None)];
        let keys = adaptive_format_keys(MIME_H264, 1920, 1080, 0.0, &unknown_stream_fps, 2.0);
        assert_eq!(key(&keys, "frame-rate"), None);
        assert_eq!(key(&keys, "operating-rate"), Some(&FormatValue::F32(50.0)));
        let nan = [variant(1920, 1080, Some(f32::NAN), None)];
        assert_eq!(max_frame_rate(MIME_H264, 30.0, &nan), 30.0);
    }

    #[test]
    fn operating_rate_is_unset_without_a_frame_rate() {
        let keys = adaptive_format_keys(MIME_H264, 1920, 1080, 0.0, &[], 1.0);
        assert_eq!(key(&keys, "operating-rate"), None);
        assert_eq!(key(&keys, "frame-rate"), None);
        assert_eq!(operating_rate(f32::NAN, 1.0), None);
        assert_eq!(operating_rate(30.0, 0.0), None);
    }

    const DEVICE_LIST: &str = "video/hevc\tc2.qti.hevc.decoder\t1\n\
        video/hevc\tc2.android.hevc.decoder\t0\n\
        video/avc\tc2.qti.avc.decoder\t1\n\
        video/hevc\tc2.qti.hevc.decoder.low_latency\t1\n\
        malformed line\n\
        video/hevc\tc2.qti.hevc.decoder\t1\n";

    #[test]
    fn decoder_list_parses_and_skips_malformed_lines() {
        let list = parse_decoder_list(DEVICE_LIST);
        assert_eq!(list.len(), 5);
        assert_eq!(
            list[1],
            DecoderEntry {
                mime: MIME_HEVC.to_string(),
                name: "c2.android.hevc.decoder".to_string(),
                hardware: false,
            }
        );
        assert!(parse_decoder_list("video/avc\tbad\0name\t1").is_empty());
    }

    #[test]
    fn hardware_candidates_exclude_software_and_other_mimes() {
        let list = parse_decoder_list(DEVICE_LIST);
        assert_eq!(
            hardware_candidates(&list, MIME_HEVC),
            vec!["c2.qti.hevc.decoder", "c2.qti.hevc.decoder.low_latency"]
        );
        assert!(hardware_candidates(&list, MIME_AV1).is_empty());
    }

    #[test]
    fn fallback_picks_the_second_hardware_decoder_when_the_first_fails() {
        let list = parse_decoder_list(DEVICE_LIST);
        let candidates = hardware_candidates(&list, MIME_HEVC);
        let mut tried = Vec::new();
        let (opened, index) = open_with_fallback(&candidates, |name| {
            tried.push(name.to_string());
            if name == "c2.qti.hevc.decoder" {
                Err("configure failed".to_string())
            } else {
                Ok(name.to_string())
            }
        })
        .expect("the second hardware decoder should open");
        assert_eq!(opened, "c2.qti.hevc.decoder.low_latency");
        assert_eq!(index, 1);
        assert!(!tried.iter().any(|n| n == "c2.android.hevc.decoder"));
    }

    #[test]
    fn fallback_reports_every_failure_when_no_decoder_opens() {
        let err =
            open_with_fallback::<()>(&["a", "b"], |name| Err(format!("{name} broke"))).unwrap_err();
        assert_eq!(err, "a: a broke; b: b broke");
        assert!(open_with_fallback::<()>(&[], |_| Ok(())).is_err());
    }

    #[test]
    fn test_h264_mapping() {
        for alias in &["h264", "H264", "avc", "AVC", "video/avc"] {
            let info = mime_for_codec_name(alias).expect("H264 should be supported");
            assert_eq!(info.mime, MIME_H264);
            assert!(info.is_nal_based);
        }
    }

    #[test]
    fn test_hevc_mapping() {
        for alias in &["hevc", "HEVC", "h265", "H265", "video/hevc"] {
            let info = mime_for_codec_name(alias).expect("HEVC should be supported");
            assert_eq!(info.mime, MIME_HEVC);
            assert!(info.is_nal_based);
        }
    }

    #[test]
    fn test_vp9_mapping() {
        for alias in &["vp9", "VP9", "vp09", "video/x-vnd.on2.vp9"] {
            let info = mime_for_codec_name(alias).expect("VP9 should be supported");
            assert_eq!(info.mime, MIME_VP9);
            assert!(!info.is_nal_based, "VP9 does not use NAL framing");
        }
    }

    #[test]
    fn test_av1_mapping() {
        for alias in &["av1", "AV1", "av01", "video/av01"] {
            let info = mime_for_codec_name(alias).expect("AV1 should be supported");
            assert_eq!(info.mime, MIME_AV1);
            assert!(!info.is_nal_based, "AV1 does not use NAL framing");
        }
    }

    #[test]
    fn test_unsupported_codecs() {
        for unsupported in &["mpeg4", "mpeg2video", "vp8", "prores", "theora", "vc1"] {
            let result = mime_for_codec_name(unsupported);
            assert!(result.is_err());
            assert!(result.unwrap_err().contains("Unsupported video codec"));
        }
    }
}
