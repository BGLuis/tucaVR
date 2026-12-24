//! Playback timeline of a file that loops.
//!
//! At the end of the file the demux thread seeks back to the start while the last seconds of the
//! pass are still queued. Restarting the timestamps and the clock at zero there leaves those frames
//! ahead of the clock by the length of the file, so the picture freezes until the clock reaches
//! them again. Instead, every pass is shifted to start where the previous one ended: timestamps
//! never go back, and the clock needs no reset. [`LoopBounds::media_position`] undoes the shift for
//! whoever needs a position inside the file.

/// Where the media starts and ends, in seconds of its own timestamps.
#[derive(Debug, Clone, Copy, PartialEq)]
pub struct LoopBounds {
    start: f64,
    end: f64,
}

impl LoopBounds {
    pub fn media_position(&self, clock: f64) -> f64 {
        if clock < self.end {
            return clock;
        }
        self.start + (clock - self.start).rem_euclid(self.end - self.start)
    }
}

/// Shift of the pass being demuxed.
#[derive(Debug)]
pub struct LoopTimeline {
    start: f64,
    /// End of the latest packet of this pass; `None` before the first one.
    pass_end: Option<f64>,
    offset: f64,
}

impl LoopTimeline {
    /// `start` is the first timestamp of the media, which is not zero in every container.
    pub fn new(start: f64) -> Self {
        Self {
            start: if start.is_finite() {
                start.max(0.0)
            } else {
                0.0
            },
            pass_end: None,
            offset: 0.0,
        }
    }

    /// Records a packet by its own timestamps, without the shift.
    pub fn observe(&mut self, pts: f64, duration: f64) {
        let end = pts + duration.max(0.0);
        self.pass_end = Some(self.pass_end.map_or(end, |latest| latest.max(end)));
    }

    /// Seconds to add to the timestamps of the pass being demuxed.
    pub fn offset(&self) -> f64 {
        self.offset
    }

    /// Starts the next pass. `None`, with the shift unchanged, when this pass had no media.
    pub fn next_pass(&mut self) -> Option<LoopBounds> {
        let end = self.pass_end.take().filter(|end| *end > self.start)?;
        self.offset += end - self.start;
        Some(LoopBounds {
            start: self.start,
            end,
        })
    }

    /// After a seek the timestamps are those of the file again.
    pub fn on_seek(&mut self) {
        self.pass_end = None;
        self.offset = 0.0;
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// One pass of `count` frames of `frame` seconds from `from`, as shifted timestamps.
    fn demux_pass(timeline: &mut LoopTimeline, from: f64, count: u32, frame: f64) -> Vec<f64> {
        (0..count)
            .map(|i| {
                let pts = from + f64::from(i) * frame;
                timeline.observe(pts, frame);
                pts + timeline.offset()
            })
            .collect()
    }

    #[test]
    fn frames_stay_one_frame_apart_across_the_end_of_the_file() {
        let mut timeline = LoopTimeline::new(0.0);
        let mut pts = demux_pass(&mut timeline, 0.0, 10, 0.5);
        for _ in 0..3 {
            timeline.next_pass();
            pts.extend(demux_pass(&mut timeline, 0.0, 10, 0.5));
        }

        assert!(
            pts.windows(2).all(|w| (w[1] - w[0] - 0.5).abs() < 1e-9),
            "{pts:?}"
        );
    }

    #[test]
    fn position_returns_to_the_start_on_every_pass() {
        let mut timeline = LoopTimeline::new(0.0);
        demux_pass(&mut timeline, 0.0, 10, 1.0);
        let bounds = timeline.next_pass().unwrap();

        assert_eq!(bounds.media_position(9.5), 9.5);
        assert_eq!(bounds.media_position(10.0), 0.0);
        assert_eq!(bounds.media_position(23.0), 3.0);
    }

    #[test]
    fn media_that_does_not_start_at_zero_loops_back_to_its_first_timestamp() {
        let mut timeline = LoopTimeline::new(100.0);
        demux_pass(&mut timeline, 100.0, 10, 1.0);
        let bounds = timeline.next_pass().unwrap();

        assert_eq!(timeline.offset(), 10.0);
        assert_eq!(bounds.media_position(109.0), 109.0);
        assert_eq!(bounds.media_position(113.0), 103.0);
    }

    #[test]
    fn a_pass_that_began_with_a_seek_ends_where_the_file_does() {
        let mut timeline = LoopTimeline::new(0.0);
        timeline.on_seek();
        demux_pass(&mut timeline, 7.0, 3, 1.0);

        timeline.next_pass();

        assert_eq!(timeline.offset(), 10.0);
    }

    #[test]
    fn the_longest_track_sets_the_length_of_a_pass() {
        let mut timeline = LoopTimeline::new(0.0);
        timeline.observe(9.0, 1.0);
        timeline.observe(13.0, 1.0);
        timeline.observe(9.5, 0.5);

        timeline.next_pass();

        assert_eq!(timeline.offset(), 14.0);
    }

    #[test]
    fn a_seek_drops_the_shift() {
        let mut timeline = LoopTimeline::new(0.0);
        demux_pass(&mut timeline, 0.0, 10, 1.0);
        timeline.next_pass();

        timeline.on_seek();

        assert_eq!(timeline.offset(), 0.0);
    }

    #[test]
    fn a_pass_without_media_does_not_move_the_timeline() {
        let mut timeline = LoopTimeline::new(0.0);

        assert_eq!(timeline.next_pass(), None);
        assert_eq!(timeline.offset(), 0.0);
    }
}
