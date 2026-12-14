//! Adaptive bitrate (ABR) selection for HLS and DASH (T8.4, #183).
//!
//! The quality follows two inputs instead of one segment's download ratio: a bandwidth estimate
//! smoothed over the last segments ([`BandwidthEstimator`]), and the demux buffer level that
//! `core` publishes through a [`BufferLevelFeed`]. The level decides the direction of a switch
//! ([`choose_variant`]), so quality goes up only when the buffer can absorb a bad segment and
//! goes down before it runs dry.

use super::playlist::HlsVariant;
use std::collections::VecDeque;
use std::sync::Arc;
use std::sync::atomic::{AtomicU64, Ordering};
use std::time::Duration;

/// Trait para variantes de bitrate (HLS ou DASH) consumidas pelo ABR.
pub trait BitrateVariant: Clone {
    fn bandwidth(&self) -> u64;
}

impl BitrateVariant for HlsVariant {
    fn bandwidth(&self) -> u64 {
        self.bandwidth
    }
}

/// Segment downloads the bandwidth estimate looks at. Media3's `DefaultBandwidthMeter` bounds its
/// window by a total weight of 2000 √bytes instead, which holds only about two 1 MB video
/// segments: too few for the median to reject a single slow one. Five samples reject two outliers
/// and still follow a lasting change within three segments.
const ESTIMATE_WINDOW: usize = 5;

/// Buffer level at or above which quality may go up (VLC `PredictiveAdaptationLogic`).
const LEVEL_MAY_GO_UP: f64 = 0.8;

/// Buffer level below which the estimate is scaled down by the level, so quality steps down
/// before the buffer runs dry; between this and [`LEVEL_MAY_GO_UP`] the variant holds (VLC
/// `PredictiveAdaptationLogic`).
const LEVEL_HOLDS: f64 = 0.5;

/// Headroom a variant's declared bandwidth needs in the estimate before it is chosen.
const BANDWIDTH_MARGIN: f64 = 1.3;

/// Weighted sliding median of the segment download rates, after Media3's
/// `DefaultBandwidthMeter`: each sample weighs √bytes, so a tiny segment moves the estimate less
/// than a large one, and the median ignores a single outlier where the last sample would not.
#[derive(Debug, Clone, Default)]
struct BandwidthEstimator {
    /// `(weight, bits per second)`, oldest first.
    samples: VecDeque<(f64, u64)>,
}

impl BandwidthEstimator {
    fn add(&mut self, bytes: usize, elapsed: Duration) {
        if bytes == 0 {
            return;
        }
        let secs = elapsed.as_secs_f64().max(0.001);
        let bps = (bytes as f64 * 8.0 / secs) as u64;
        if self.samples.len() == ESTIMATE_WINDOW {
            self.samples.pop_front();
        }
        self.samples.push_back(((bytes as f64).sqrt(), bps));
    }

    /// The rate at which the samples sorted by rate reach half of the total weight (Media3
    /// `SlidingPercentile.getPercentile(0.5)`); `None` before the first sample.
    fn estimate(&self) -> Option<u64> {
        let mut sorted: Vec<(f64, u64)> = self.samples.iter().copied().collect();
        sorted.sort_by_key(|&(_, bps)| bps);
        let half_weight = sorted.iter().map(|&(weight, _)| weight).sum::<f64>() / 2.0;
        let mut accumulated = 0.0;
        for &(weight, bps) in &sorted {
            accumulated += weight;
            if accumulated >= half_weight {
                return Some(bps);
            }
        }
        sorted.last().map(|&(_, bps)| bps)
    }
}

/// Demux buffer level shared between `core` (the demux thread writes it) and an HLS/DASH source
/// (it reads it on each segment download): seconds of media queued ahead of playback over the
/// playing target, in `[0, 1]`. Unknown until `core` publishes it, and again after `clear`: from
/// a seek or the start of a session until the buffer first fills, it is low by construction, not
/// because the network is slow, so it must not pull the quality down.
#[derive(Debug, Clone)]
pub struct BufferLevelFeed(Arc<AtomicU64>);

impl Default for BufferLevelFeed {
    fn default() -> Self {
        Self(Arc::new(AtomicU64::new(f64::NAN.to_bits())))
    }
}

impl BufferLevelFeed {
    pub fn publish(&self, buffered_sec: f64, target_sec: f64) {
        let level = if target_sec > 0.0 && buffered_sec.is_finite() {
            (buffered_sec / target_sec).clamp(0.0, 1.0)
        } else {
            f64::NAN
        };
        self.0.store(level.to_bits(), Ordering::Relaxed);
    }

    pub fn clear(&self) {
        self.0.store(f64::NAN.to_bits(), Ordering::Relaxed);
    }

    pub fn level(&self) -> Option<f64> {
        let level = f64::from_bits(self.0.load(Ordering::Relaxed));
        (!level.is_nan()).then_some(level)
    }
}

/// Highest variant whose bandwidth, with [`BANDWIDTH_MARGIN`], fits in `budget_bps`; the lowest
/// one when none fits. `bandwidths` is sorted ascending, as both playlist parsers leave it.
fn best_sustained(bandwidths: &[u64], budget_bps: f64) -> usize {
    bandwidths
        .iter()
        .rposition(|&bw| bw as f64 * BANDWIDTH_MARGIN <= budget_bps)
        .unwrap_or(0)
}

/// Variant to download next, as a pure function of the variants' bandwidths (ascending), the
/// current variant, the bandwidth estimate and the buffer level, after VLC's
/// `PredictiveAdaptationLogic`:
/// - level ≥ 0.8: the best variant the estimate sustains, never below the current one;
/// - 0.5 ≤ level < 0.8: the current variant;
/// - level < 0.5: the best variant the estimate scaled by the level sustains, never above the
///   current one;
/// - unknown level (the buffer is still filling): the best variant the estimate sustains, never
///   above the current one, as Media3's `AdaptiveTrackSelection` decides by bandwidth and does not
///   go up with little buffered;
/// - no estimate yet: the current variant.
pub fn choose_variant(
    bandwidths: &[u64],
    current: usize,
    estimate_bps: Option<u64>,
    buffer_level: Option<f64>,
) -> usize {
    let Some(estimate) = estimate_bps else {
        return current;
    };
    let estimate = estimate as f64;
    let Some(level) = buffer_level else {
        return best_sustained(bandwidths, estimate).min(current);
    };
    if level >= LEVEL_MAY_GO_UP {
        best_sustained(bandwidths, estimate).max(current)
    } else if level >= LEVEL_HOLDS {
        current
    } else {
        best_sustained(bandwidths, estimate * level).min(current)
    }
}

#[derive(Debug, Clone)]
pub struct AdaptiveBitrateManager<V: BitrateVariant = HlsVariant> {
    variants: Vec<V>,
    current_index: usize,
    manual_override: Option<usize>,
    estimator: BandwidthEstimator,
    last_buffer_level: Option<f64>,
}

impl<V: BitrateVariant> AdaptiveBitrateManager<V> {
    pub fn new(variants: Vec<V>) -> Self {
        let initial_index = if variants.len() > 1 {
            // Inicia na variante do meio ou 720p para começar rápido sem estourar banda
            variants.len() / 2
        } else {
            0
        };

        Self {
            variants,
            current_index: initial_index,
            manual_override: None,
            estimator: BandwidthEstimator::default(),
            last_buffer_level: None,
        }
    }

    pub fn variants(&self) -> &[V] {
        &self.variants
    }

    pub fn current_variant_index(&self) -> usize {
        self.manual_override.unwrap_or(self.current_index)
    }

    pub fn current_variant(&self) -> Option<&V> {
        let idx = self.current_variant_index();
        self.variants.get(idx)
    }

    pub fn set_manual_override(&mut self, variant_index: Option<usize>) {
        if let Some(idx) = variant_index {
            if idx < self.variants.len() {
                self.manual_override = Some(idx);
            }
        } else {
            self.manual_override = None;
        }
    }

    pub fn is_auto(&self) -> bool {
        self.manual_override.is_none()
    }

    /// Smoothed download rate in bits/s; `None` before the first segment.
    pub fn bandwidth_estimate(&self) -> Option<u64> {
        self.estimator.estimate()
    }

    /// Buffer level passed with the last segment download, `None` when it was unknown.
    pub fn last_buffer_level(&self) -> Option<f64> {
        self.last_buffer_level
    }

    /// Records one segment download in the bandwidth estimate without deciding a variant, for a
    /// stream that cannot switch mid-stream.
    pub fn record_bandwidth_sample(
        &mut self,
        bytes_downloaded: usize,
        download_duration: Duration,
    ) {
        self.estimator.add(bytes_downloaded, download_duration);
    }

    /// Records one segment download and decides the next variant from the bandwidth estimate and
    /// `buffer_level` (see [`choose_variant`]). Returns `true` when the variant changed.
    pub fn record_segment_download(
        &mut self,
        bytes_downloaded: usize,
        download_duration: Duration,
        buffer_level: Option<f64>,
    ) -> bool {
        self.estimator.add(bytes_downloaded, download_duration);
        self.last_buffer_level = buffer_level;

        // The estimate keeps learning under a manual override, so going back to auto starts warm.
        if self.manual_override.is_some() || self.variants.len() <= 1 {
            return false;
        }

        let bandwidths: Vec<u64> = self.variants.iter().map(|v| v.bandwidth()).collect();
        let estimate = self.estimator.estimate();
        let next = choose_variant(&bandwidths, self.current_index, estimate, buffer_level);
        if next == self.current_index {
            return false;
        }

        let level = buffer_level.map_or_else(
            || "unknown (filling)".to_string(),
            |level| format!("{:.0}%", level * 100.0),
        );
        log::info!(
            "ABR: variant {} -> {} (estimate {} kbps, buffer level {level})",
            self.current_index,
            next,
            estimate.unwrap_or(0) / 1000,
        );
        self.current_index = next;
        true
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn test_variants() -> Vec<HlsVariant> {
        vec![
            HlsVariant {
                bandwidth: 500_000,
                resolution: Some((640, 360)),
                codecs: None,
                frame_rate: None,
                url: "360p.m3u8".into(),
            },
            HlsVariant {
                bandwidth: 2_000_000,
                resolution: Some((1280, 720)),
                codecs: None,
                frame_rate: None,
                url: "720p.m3u8".into(),
            },
            HlsVariant {
                bandwidth: 6_000_000,
                resolution: Some((1920, 1080)),
                codecs: None,
                frame_rate: None,
                url: "1080p.m3u8".into(),
            },
        ]
    }

    /// 1 MB in one second: 8 Mbps, enough for 1080p (6 Mbps × 1.3 = 7.8 Mbps).
    const FAST: Duration = Duration::from_secs(1);
    /// 1 MB in eight seconds: 1 Mbps, below what 720p needs.
    const SLOW: Duration = Duration::from_secs(8);
    const SEGMENT_BYTES: usize = 1_000_000;

    #[test]
    fn full_buffer_with_enough_bandwidth_goes_up() {
        let mut abr = AdaptiveBitrateManager::new(test_variants());
        assert_eq!(abr.current_variant_index(), 1);

        assert!(abr.record_segment_download(SEGMENT_BYTES, FAST, Some(0.9)));
        assert_eq!(abr.current_variant_index(), 2);
    }

    #[test]
    fn buffer_at_exactly_80_percent_may_go_up() {
        let mut abr = AdaptiveBitrateManager::new(test_variants());
        assert!(abr.record_segment_download(SEGMENT_BYTES, FAST, Some(0.8)));
        assert_eq!(abr.current_variant_index(), 2);
    }

    #[test]
    fn buffer_just_under_80_percent_holds_even_with_enough_bandwidth() {
        let mut abr = AdaptiveBitrateManager::new(test_variants());
        assert!(!abr.record_segment_download(SEGMENT_BYTES, FAST, Some(0.79)));
        assert_eq!(abr.current_variant_index(), 1);
    }

    #[test]
    fn buffer_at_exactly_half_holds_even_with_little_bandwidth() {
        let mut abr = AdaptiveBitrateManager::new(test_variants());
        assert!(!abr.record_segment_download(SEGMENT_BYTES, SLOW, Some(0.5)));
        assert_eq!(abr.current_variant_index(), 1);
    }

    #[test]
    fn full_buffer_without_enough_bandwidth_does_not_go_up() {
        let mut abr = AdaptiveBitrateManager::new(test_variants());
        // 4 Mbps sustains 720p (2.6 Mbps) but not 1080p (7.8 Mbps).
        assert!(!abr.record_segment_download(SEGMENT_BYTES, Duration::from_secs(2), Some(0.9)));
        assert_eq!(abr.current_variant_index(), 1);
    }

    #[test]
    fn full_buffer_never_steps_down_even_with_little_bandwidth() {
        let mut abr = AdaptiveBitrateManager::new(test_variants());
        // 1 Mbps sustains only 360p, but a 90 % buffer can absorb it: 720p holds.
        assert!(!abr.record_segment_download(SEGMENT_BYTES, SLOW, Some(0.9)));
        assert_eq!(abr.current_variant_index(), 1);
    }

    #[test]
    fn buffer_at_30_percent_never_goes_up_even_with_plenty_of_bandwidth() {
        let mut abr = AdaptiveBitrateManager::new(test_variants());
        for _ in 0..ESTIMATE_WINDOW {
            // 80 Mbps: ten times what 1080p needs.
            abr.record_segment_download(SEGMENT_BYTES, Duration::from_millis(100), Some(0.3));
        }
        assert_eq!(abr.current_variant_index(), 1);
    }

    #[test]
    fn buffer_at_10_percent_steps_down() {
        let mut abr = AdaptiveBitrateManager::new(test_variants());
        // 3 Mbps sustains the current 720p (2.6 Mbps) at a full buffer, but the buffer is
        // draining: scaled by the level (0.3 Mbps) no variant fits, so the lowest one.
        assert!(abr.record_segment_download(SEGMENT_BYTES, Duration::from_millis(2667), Some(0.1)));
        assert_eq!(abr.current_variant_index(), 0);
    }

    #[test]
    fn buffer_just_under_half_steps_down() {
        let mut abr = AdaptiveBitrateManager::new(test_variants());
        // 5 Mbps sustains 720p (2.6 Mbps) at a full buffer; scaled by 45 % (2.25 Mbps) it does not.
        assert!(abr.record_segment_download(
            SEGMENT_BYTES,
            Duration::from_millis(1600),
            Some(0.45)
        ));
        assert_eq!(abr.current_variant_index(), 0);
    }

    #[test]
    fn buffer_between_half_and_eighty_percent_holds() {
        let mut abr = AdaptiveBitrateManager::new(test_variants());
        assert!(!abr.record_segment_download(SEGMENT_BYTES, FAST, Some(0.6)));
        assert!(!abr.record_segment_download(SEGMENT_BYTES, SLOW, Some(0.6)));
        assert_eq!(abr.current_variant_index(), 1);
    }

    #[test]
    fn filling_buffer_never_goes_up() {
        let mut abr = AdaptiveBitrateManager::new(test_variants());
        assert!(!abr.record_segment_download(SEGMENT_BYTES, FAST, None));
        assert_eq!(abr.current_variant_index(), 1);
    }

    #[test]
    fn filling_buffer_holds_while_the_estimate_sustains_the_variant() {
        let mut abr = AdaptiveBitrateManager::new(test_variants());
        // 4 Mbps sustains 720p (2.6 Mbps). A known level this low (e.g. 10 %) would scale the
        // estimate under 360p; the filling buffer must not.
        assert!(!abr.record_segment_download(SEGMENT_BYTES, Duration::from_secs(2), None));
        assert_eq!(abr.current_variant_index(), 1);
    }

    #[test]
    fn filling_buffer_steps_down_when_the_estimate_cannot_sustain_the_variant() {
        let mut abr = AdaptiveBitrateManager::new(test_variants());
        // 1 Mbps sustains only 360p (0.65 Mbps): waiting for the buffer to fill would stall.
        assert!(abr.record_segment_download(SEGMENT_BYTES, SLOW, None));
        assert_eq!(abr.current_variant_index(), 0);
    }

    #[test]
    fn bandwidth_sample_feeds_the_estimate_without_switching() {
        let mut abr = AdaptiveBitrateManager::new(test_variants());
        abr.record_bandwidth_sample(SEGMENT_BYTES, SLOW);
        assert_eq!(abr.bandwidth_estimate(), Some(1_000_000));
        assert_eq!(abr.current_variant_index(), 1);
    }

    #[test]
    fn one_slow_segment_among_fast_ones_does_not_step_down() {
        let mut abr = AdaptiveBitrateManager::new(test_variants());
        for _ in 0..4 {
            abr.record_segment_download(SEGMENT_BYTES, FAST, Some(0.4));
        }
        // At 40 % the estimate is scaled by the level: 8 Mbps × 0.4 = 3.2 Mbps still sustains
        // 720p, while the slow sample alone (1 Mbps × 0.4) would drop to 360p.
        assert!(!abr.record_segment_download(SEGMENT_BYTES, SLOW, Some(0.4)));
        assert_eq!(abr.current_variant_index(), 1);
        assert_eq!(abr.bandwidth_estimate(), Some(8_000_000));
    }

    #[test]
    fn a_lasting_bandwidth_drop_reaches_the_estimate() {
        let mut abr = AdaptiveBitrateManager::new(test_variants());
        for _ in 0..ESTIMATE_WINDOW {
            abr.record_segment_download(SEGMENT_BYTES, FAST, None);
        }
        for _ in 0..3 {
            abr.record_segment_download(SEGMENT_BYTES, SLOW, None);
        }
        assert_eq!(abr.bandwidth_estimate(), Some(1_000_000));
    }

    #[test]
    fn estimate_weighs_samples_by_the_square_root_of_their_bytes() {
        let mut estimator = BandwidthEstimator::default();
        // Two large fast samples (weight 1000 each) against three tiny slow ones (weight 100
        // each): by count the slow ones are the median, by weight the fast ones are.
        estimator.add(SEGMENT_BYTES, FAST);
        estimator.add(SEGMENT_BYTES, FAST);
        for _ in 0..3 {
            estimator.add(10_000, Duration::from_secs(1));
        }
        assert_eq!(estimator.estimate(), Some(8_000_000));
    }

    #[test]
    fn abr_manual_override_locks_variant() {
        let mut abr = AdaptiveBitrateManager::new(test_variants());
        abr.set_manual_override(Some(2)); // Trava 1080p

        // Slow downloads and a nearly empty buffer still keep 1080p
        for _ in 0..5 {
            assert!(!abr.record_segment_download(100_000, Duration::from_secs(10), Some(0.05)));
            assert_eq!(abr.current_variant_index(), 2);
        }
    }

    #[test]
    fn buffer_level_feed_is_unknown_until_published_and_after_clear() {
        let feed = BufferLevelFeed::default();
        assert_eq!(feed.level(), None);

        let reader = feed.clone();
        feed.publish(6.0, 8.0);
        assert_eq!(reader.level(), Some(0.75));

        feed.publish(20.0, 8.0);
        assert_eq!(reader.level(), Some(1.0));

        feed.clear();
        assert_eq!(reader.level(), None);
    }
}
