//! Decoder for the modified UTF-8 that JNI's `GetStringUTFChars` returns.
//!
//! It differs from UTF-8 in two ways: NUL is the two bytes `C0 80`, and a character above U+FFFF is
//! a pair of three-byte surrogates. Both are invalid UTF-8.
//!
//! ART departs from that: it writes a character above U+FFFF as the four bytes of plain UTF-8, so
//! a string with a NUL and an emoji is neither encoding, but a mix of the two.

/// `None` when `bytes` is neither UTF-8 nor modified UTF-8, nor the mix that ART writes.
pub fn decode(bytes: &[u8]) -> Option<String> {
    if let Ok(text) = std::str::from_utf8(bytes) {
        return Some(text.to_string());
    }
    let mut units = Vec::with_capacity(bytes.len());
    let mut rest = bytes;
    while let [first, tail @ ..] = rest {
        let continuation = |i: usize| {
            tail.get(i)
                .filter(|byte| **byte & 0xC0 == 0x80)
                .map(|byte| u16::from(byte & 0x3F))
        };
        if *first >= 0xF0 {
            let character = std::str::from_utf8(rest.get(..4)?).ok()?;
            units.extend(character.encode_utf16());
            rest = &rest[4..];
            continue;
        }
        let (unit, length) = match first {
            0x00..=0x7F => (u16::from(*first), 1),
            0xC0..=0xDF => (u16::from(first & 0x1F) << 6 | continuation(0)?, 2),
            0xE0..=0xEF => (
                u16::from(first & 0x0F) << 12 | continuation(0)? << 6 | continuation(1)?,
                3,
            ),
            _ => return None,
        };
        units.push(unit);
        rest = &rest[length..];
    }
    String::from_utf16(&units).ok()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn nul_separators_survive() {
        assert_eq!(
            decode(b"smb://nas:445\xC0\x80share\xC0\x80a\xC3\xA7\xC3\xA3o.mkv").as_deref(),
            Some("smb://nas:445\0share\0ação.mkv")
        );
    }

    #[test]
    fn a_surrogate_pair_is_one_character() {
        assert_eq!(
            decode(b"\xED\xA0\xBC\xED\xBE\xAC.mp4").as_deref(),
            Some("\u{1F3AC}.mp4")
        );
    }

    #[test]
    fn art_mixes_nul_separators_with_four_byte_characters() {
        assert_eq!(
            decode(b"ftp://nas:21\xC0\x80\xF0\x9F\x8E\xAC a\xC3\xA7\xC3\xA3o.mp4").as_deref(),
            Some("ftp://nas:21\0\u{1F3AC} ação.mp4")
        );
    }

    #[test]
    fn plain_utf8_is_unchanged() {
        for text in ["", "clip.mp4", "日本.mkv", "\u{1F3AC}"] {
            assert_eq!(decode(text.as_bytes()).as_deref(), Some(text));
        }
    }

    #[test]
    fn malformed_bytes_are_rejected() {
        for bytes in [
            &b"\xC0"[..],
            b"\xC0a",
            b"\xE3\x81",
            b"\xFF",
            b"\xC0\x80\xF0\x9F\x8E",
            b"\xC0\x80\xF0\x9Fab",
            b"\x80",
            b"\xED\xA0\xBC",
        ] {
            assert_eq!(decode(bytes), None, "{bytes:x?}");
        }
    }
}
