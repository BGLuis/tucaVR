//! Visible area of a decoded video buffer.
//!
//! Hardware decoders align the buffer to their macroblock size, so an H.264
//! 1920x1080 stream can arrive in a 1920x1088 buffer. The crop rectangle the
//! `AImage` carries says which pixels are picture; the rest is padding the
//! renderer must not sample.

/// A rectangle in buffer pixels. `right` and `bottom` are exclusive, the
/// `AImageCropRect` convention (NDK `NdkImage.h`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct CropRect {
    pub left: u32,
    pub top: u32,
    pub right: u32,
    pub bottom: u32,
}

impl CropRect {
    pub fn full(buffer_width: u32, buffer_height: u32) -> Self {
        Self {
            left: 0,
            top: 0,
            right: buffer_width,
            bottom: buffer_height,
        }
    }

    pub fn width(&self) -> u32 {
        self.right - self.left
    }

    pub fn height(&self) -> u32 {
        self.bottom - self.top
    }
}

/// The crop to sample: the decoder's rectangle when it lies inside the buffer
/// and is at least 2x2, otherwise the whole buffer. Same rule as VLC's
/// `mediacodec.c`, which drops a crop that leaves the buffer or is degenerate.
pub fn visible_rect(
    left: i32,
    top: i32,
    right: i32,
    bottom: i32,
    buffer_width: u32,
    buffer_height: u32,
) -> CropRect {
    let full = CropRect::full(buffer_width, buffer_height);
    let (Ok(left), Ok(top), Ok(right), Ok(bottom)) = (
        u32::try_from(left),
        u32::try_from(top),
        u32::try_from(right),
        u32::try_from(bottom),
    ) else {
        return full;
    };
    let inside = right <= buffer_width && bottom <= buffer_height;
    let at_least_two_pixels = right > left.saturating_add(1) && bottom > top.saturating_add(1);
    if inside && at_least_two_pixels {
        CropRect {
            left,
            top,
            right,
            bottom,
        }
    } else {
        full
    }
}

/// Packs a crop into one word, 16 bits per edge (`left, top, right, bottom`
/// from the high bits down), so it crosses the C ABI next to the frame. `0`
/// means "no crop, sample the whole buffer": it is what an edge past 65535
/// packs to, and what the renderer reads before the first frame.
pub fn pack_crop(rect: CropRect) -> u64 {
    let edges = [rect.left, rect.top, rect.right, rect.bottom];
    if edges.iter().any(|&edge| edge > u32::from(u16::MAX)) {
        return 0;
    }
    edges
        .iter()
        .fold(0u64, |packed, &edge| (packed << 16) | u64::from(edge))
}

#[cfg(test)]
mod tests {
    use super::*;

    const H264_1080P_BUFFER: (u32, u32) = (1920, 1088);

    #[test]
    fn crop_inside_the_buffer_is_kept() {
        let rect = visible_rect(0, 0, 1920, 1080, H264_1080P_BUFFER.0, H264_1080P_BUFFER.1);
        assert_eq!(rect, CropRect::full(1920, 1080));
        assert_eq!((rect.width(), rect.height()), (1920, 1080));
    }

    #[test]
    fn crop_with_an_offset_is_kept() {
        let rect = visible_rect(8, 4, 1912, 1084, 1920, 1088);
        assert_eq!(
            rect,
            CropRect {
                left: 8,
                top: 4,
                right: 1912,
                bottom: 1084
            }
        );
    }

    #[test]
    fn crop_equal_to_the_buffer_is_the_full_buffer() {
        assert_eq!(
            visible_rect(0, 0, 3840, 2160, 3840, 2160),
            CropRect::full(3840, 2160)
        );
    }

    #[test]
    fn crop_whose_right_edge_passes_the_width_falls_back_to_the_full_buffer() {
        assert_eq!(
            visible_rect(0, 0, 1921, 1080, 1920, 1088),
            CropRect::full(1920, 1088)
        );
    }

    #[test]
    fn crop_whose_bottom_edge_passes_the_height_falls_back_to_the_full_buffer() {
        assert_eq!(
            visible_rect(0, 0, 1920, 1089, 1920, 1088),
            CropRect::full(1920, 1088)
        );
    }

    #[test]
    fn negative_edges_fall_back_to_the_full_buffer() {
        assert_eq!(
            visible_rect(-1, 0, 1920, 1080, 1920, 1088),
            CropRect::full(1920, 1088)
        );
        assert_eq!(
            visible_rect(0, -1, 1920, 1080, 1920, 1088),
            CropRect::full(1920, 1088)
        );
    }

    #[test]
    fn inverted_or_degenerate_crop_falls_back_to_the_full_buffer() {
        assert_eq!(
            visible_rect(100, 0, 50, 1080, 1920, 1088),
            CropRect::full(1920, 1088)
        );
        assert_eq!(
            visible_rect(0, 0, 1, 1080, 1920, 1088),
            CropRect::full(1920, 1088)
        );
        assert_eq!(
            visible_rect(0, 500, 1920, 501, 1920, 1088),
            CropRect::full(1920, 1088)
        );
        assert_eq!(
            visible_rect(0, 0, 0, 0, 1920, 1088),
            CropRect::full(1920, 1088)
        );
    }

    #[test]
    fn pack_puts_left_top_right_bottom_from_the_high_bits_down() {
        let packed = pack_crop(CropRect {
            left: 8,
            top: 4,
            right: 1912,
            bottom: 1084,
        });
        assert_eq!(packed >> 48, 8);
        assert_eq!((packed >> 32) & 0xFFFF, 4);
        assert_eq!((packed >> 16) & 0xFFFF, 1912);
        assert_eq!(packed & 0xFFFF, 1084);
    }

    #[test]
    fn crop_that_does_not_fit_16_bits_packs_to_no_crop() {
        assert_eq!(pack_crop(CropRect::full(65536, 1080)), 0);
        assert_ne!(pack_crop(CropRect::full(65535, 1080)), 0);
    }
}
