//! Where the listing thumbnail is decoded from (`core::thumbnail`): a primary seek target, then
//! later fallbacks when that frame comes out black.

// T13.3: primary target is ~10% of duration (Phase 0.2 §13) — a better heuristic than a fixed
// timestamp to skip intros/fade-ins in long videos (common in VR180 8K, see below). Clamped to
// [1 s, 30 s]: without clamping, a 5 s clip would seek to 0.5 s and a 2 h movie would seek to
// 12 min. Unknown duration (`duration_us <= 0`) falls back to 1 s.
pub const MIN_SEEK_TARGET_US: i64 = 1_000_000;
pub const MAX_SEEK_TARGET_US: i64 = 30_000_000;

pub fn primary_seek_target_us(duration_us: i64) -> i64 {
    if duration_us <= 0 {
        return MIN_SEEK_TARGET_US;
    }
    (duration_us / 10).clamp(MIN_SEEK_TARGET_US, MAX_SEEK_TARGET_US)
}

// Observed on real VR180 8K files: most tested videos have a black fade-in/intro longer than 1 s,
// so the primary seek alone produced ~73% black network thumbnails. `core::thumbnail` checks the
// decoded frame (`is_effectively_black`) and tries at most these two later targets before
// accepting the result.
pub const FALLBACK_SEEK_TARGETS_US: [i64; 2] = [5_000_000, 15_000_000];

/// The fallbacks to try after `primary_us`, without the one the primary seek already decoded: a
/// 50 s clip has its primary at 5 s, and seeking there again redid the same network fetch and
/// decode to get the same black frame.
pub fn fallback_seek_targets_us(primary_us: i64) -> impl Iterator<Item = i64> {
    FALLBACK_SEEK_TARGETS_US
        .into_iter()
        .filter(move |&target| target != primary_us)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn primary_target_is_a_tenth_of_the_duration_clamped_to_1_and_30_s() {
        assert_eq!(primary_seek_target_us(0), MIN_SEEK_TARGET_US);
        assert_eq!(primary_seek_target_us(5_000_000), MIN_SEEK_TARGET_US);
        assert_eq!(primary_seek_target_us(120_000_000), 12_000_000);
        assert_eq!(primary_seek_target_us(7_200_000_000), MAX_SEEK_TARGET_US);
    }

    #[test]
    fn a_fallback_equal_to_the_primary_target_is_not_tried_twice() {
        let primary = primary_seek_target_us(50_000_000);
        assert_eq!(primary, 5_000_000);
        assert_eq!(
            fallback_seek_targets_us(primary).collect::<Vec<_>>(),
            vec![15_000_000]
        );
        assert_eq!(
            fallback_seek_targets_us(primary_seek_target_us(150_000_000)).collect::<Vec<_>>(),
            vec![5_000_000]
        );
    }

    #[test]
    fn distinct_fallbacks_are_all_kept_in_order() {
        assert_eq!(
            fallback_seek_targets_us(MIN_SEEK_TARGET_US).collect::<Vec<_>>(),
            FALLBACK_SEEK_TARGETS_US.to_vec()
        );
    }
}
