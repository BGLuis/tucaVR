//! Bounded recovery for a hardware video decoder that starts failing mid-stream (#179).
//!
//! In synchronous mode the NDK gives no action code with a failed queue or dequeue
//! (`AMediaCodecActionCode_isRecoverable`/`isTransient` only reach the asynchronous error
//! callback), so the caller cannot tell a transient error from a fatal one. Deleting and
//! recreating the codec is the one action valid for every class, so a run of consecutive errors
//! triggers a reload, and a fixed number of reloads per session keeps a decoder that fails on
//! every attempt from reloading forever.
//!
//! The Quest 3 decoder raises no error at all on corrupt H.264: it accepts every packet and stops
//! returning frames. A long run of accepted packets with no frame is therefore a failure too.
//!
//! Zero I/O: tested with `cargo test -p media-logic decoder_recovery`.

use std::time::{Duration, Instant};

/// Errors in a row, with no success between them, that trigger a reload. A starting value.
pub const CONSECUTIVE_ERRORS_BEFORE_RELOAD: u32 = 3;

/// Reloads allowed per playback session, one load of a file: seeks and the loop back to the start
/// at the end of the file keep the count, so a region that breaks the decoder on every pass ends
/// playback on the third pass instead of reloading forever. The next run of errors is fatal.
pub const MAX_RELOADS_PER_SESSION: u32 = 2;

/// How long the decoder may keep refusing input before that counts as one error, so a codec that
/// wedges without raising one still reaches a reload. A starting value: the Quest 3 decodes 8K
/// HEVC at about 50 fps, about 20 ms a frame, so two seconds is far past normal backpressure.
pub const INPUT_STALL_TIMEOUT: Duration = Duration::from_secs(2);

/// Packets accepted with no frame returned that count as a failed decoder. Above the reorder depth
/// (16 frames in H.264 and HEVC) plus the frames a hardware decoder keeps in flight, so a healthy
/// decoder always returns a frame before this many.
pub const OUTPUT_STALL_PACKETS: u32 = 60;

/// Time without a frame that must also pass, since after a seek the packets arrive in a burst.
pub const OUTPUT_STALL_TIMEOUT: Duration = Duration::from_secs(2);

/// Media time a recreated decoder waits for a keyframe. Without a limit, a file corrupt to its end,
/// where FFmpeg marks no packet as a keyframe, stays on a frozen frame. Past the keyframe interval
/// of common files (x264 defaults to 250 frames).
pub const MAX_KEYFRAME_WAIT_SEC: f64 = 12.0;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum RecoveryAction {
    Continue,
    /// Recreate the decoder. `attempt` counts from 1 to `MAX_RELOADS_PER_SESSION`.
    Reload {
        attempt: u32,
    },
    /// Report the error and stop playback.
    Fatal,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum PacketAction {
    Decode,
    Skip,
    /// No keyframe came: report the error and stop playback.
    GiveUp,
}

/// Recovery state of one playback session's video decoder.
#[derive(Debug, Default)]
pub struct DecoderRecovery {
    consecutive_errors: u32,
    reloads: u32,
    awaiting_keyframe: bool,
    /// Time of the first packet skipped while `awaiting_keyframe`.
    skipping_since_sec: Option<f64>,
    packets_without_output: u32,
    /// When the first of `packets_without_output` was queued.
    without_output_since: Option<Instant>,
}

impl DecoderRecovery {
    pub fn on_frame_output(&mut self) {
        self.consecutive_errors = 0;
        self.on_flush();
    }

    pub fn on_packet_queued(&mut self, now: Instant) {
        self.consecutive_errors = 0;
        self.packets_without_output += 1;
        self.without_output_since.get_or_insert(now);
    }

    /// The decoder dropped what it held, so the packets queued so far will return no frame.
    pub fn on_flush(&mut self) {
        self.packets_without_output = 0;
        self.without_output_since = None;
        self.skipping_since_sec = None;
    }

    /// Whether the decoder keeps accepting packets but stopped returning frames.
    pub fn is_output_stalled(&self, now: Instant) -> bool {
        self.packets_without_output >= OUTPUT_STALL_PACKETS
            && self
                .without_output_since
                .is_some_and(|since| now.duration_since(since) >= OUTPUT_STALL_TIMEOUT)
    }

    /// The output stalled. Already the result of many packets, so it does not wait for more.
    pub fn on_output_stall(&mut self) -> RecoveryAction {
        self.reload_or_give_up()
    }

    /// A queue or dequeue call failed.
    pub fn on_error(&mut self) -> RecoveryAction {
        self.consecutive_errors += 1;
        if self.consecutive_errors < CONSECUTIVE_ERRORS_BEFORE_RELOAD {
            return RecoveryAction::Continue;
        }
        self.reload_or_give_up()
    }

    fn reload_or_give_up(&mut self) -> RecoveryAction {
        self.consecutive_errors = 0;
        self.on_flush();
        if self.reloads >= MAX_RELOADS_PER_SESSION {
            return RecoveryAction::Fatal;
        }
        self.reloads += 1;
        self.awaiting_keyframe = true;
        RecoveryAction::Reload {
            attempt: self.reloads,
        }
    }

    /// What to do with the next packet, at `pts_sec` on the playback timeline. A recreated decoder
    /// has no reference frames, so packets are skipped until the next keyframe. Resuming there
    /// instead of seeking back to the previous keyframe skips the region that broke the decoder
    /// rather than decoding it again.
    pub fn next_packet(&mut self, is_key: bool, pts_sec: f64) -> PacketAction {
        if is_key {
            self.awaiting_keyframe = false;
        }
        if !self.awaiting_keyframe {
            return PacketAction::Decode;
        }
        let since = *self.skipping_since_sec.get_or_insert(pts_sec);
        if pts_sec - since >= MAX_KEYFRAME_WAIT_SEC {
            PacketAction::GiveUp
        } else {
            PacketAction::Skip
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn fail(recovery: &mut DecoderRecovery, times: u32) -> RecoveryAction {
        let mut action = RecoveryAction::Continue;
        for _ in 0..times {
            action = recovery.on_error();
        }
        action
    }

    #[test]
    fn fewer_errors_than_the_threshold_keep_the_decoder() {
        let mut recovery = DecoderRecovery::default();

        assert_eq!(fail(&mut recovery, 2), RecoveryAction::Continue);
    }

    #[test]
    fn three_consecutive_errors_reload_the_decoder() {
        let mut recovery = DecoderRecovery::default();

        assert_eq!(fail(&mut recovery, 2), RecoveryAction::Continue);
        assert_eq!(recovery.on_error(), RecoveryAction::Reload { attempt: 1 });
    }

    #[test]
    fn a_success_resets_the_error_count() {
        let mut recovery = DecoderRecovery::default();

        fail(&mut recovery, 2);
        recovery.on_frame_output();

        assert_eq!(fail(&mut recovery, 2), RecoveryAction::Continue);
        assert_eq!(recovery.on_error(), RecoveryAction::Reload { attempt: 1 });
    }

    #[test]
    fn each_reload_needs_a_new_run_of_errors() {
        let mut recovery = DecoderRecovery::default();

        assert_eq!(
            fail(&mut recovery, 3),
            RecoveryAction::Reload { attempt: 1 }
        );
        assert_eq!(fail(&mut recovery, 2), RecoveryAction::Continue);
        assert_eq!(recovery.on_error(), RecoveryAction::Reload { attempt: 2 });
    }

    #[test]
    fn the_third_reload_is_fatal() {
        let mut recovery = DecoderRecovery::default();

        assert_eq!(
            fail(&mut recovery, 3),
            RecoveryAction::Reload { attempt: 1 }
        );
        assert_eq!(
            fail(&mut recovery, 3),
            RecoveryAction::Reload { attempt: 2 }
        );
        assert_eq!(fail(&mut recovery, 3), RecoveryAction::Fatal);
    }

    #[test]
    fn a_success_does_not_restore_the_reload_budget() {
        let mut recovery = DecoderRecovery::default();

        fail(&mut recovery, 3);
        fail(&mut recovery, 3);
        recovery.on_frame_output();

        assert_eq!(fail(&mut recovery, 3), RecoveryAction::Fatal);
    }

    #[test]
    fn packets_pass_before_any_reload() {
        let mut recovery = DecoderRecovery::default();

        assert_eq!(recovery.next_packet(false, 0.0), PacketAction::Decode);
        assert_eq!(recovery.next_packet(true, 0.03), PacketAction::Decode);
    }

    #[test]
    fn after_a_reload_packets_are_skipped_until_a_keyframe() {
        let mut recovery = DecoderRecovery::default();
        fail(&mut recovery, 3);

        assert_eq!(recovery.next_packet(false, 15.0), PacketAction::Skip);
        assert_eq!(recovery.next_packet(false, 23.0), PacketAction::Skip);
        assert_eq!(recovery.next_packet(true, 23.3), PacketAction::Decode);
        assert_eq!(recovery.next_packet(false, 60.0), PacketAction::Decode);
    }

    #[test]
    fn a_keyframe_that_never_comes_ends_the_wait() {
        let mut recovery = DecoderRecovery::default();
        fail(&mut recovery, 3);

        assert_eq!(recovery.next_packet(false, 15.0), PacketAction::Skip);
        assert_eq!(
            recovery.next_packet(false, 15.0 + MAX_KEYFRAME_WAIT_SEC),
            PacketAction::GiveUp
        );
    }

    #[test]
    fn a_seek_restarts_the_wait_for_a_keyframe() {
        let mut recovery = DecoderRecovery::default();
        fail(&mut recovery, 3);
        recovery.next_packet(false, 15.0);

        recovery.on_flush();

        assert_eq!(recovery.next_packet(false, 300.0), PacketAction::Skip);
    }

    #[test]
    fn errors_below_the_threshold_do_not_skip_packets() {
        let mut recovery = DecoderRecovery::default();
        fail(&mut recovery, 2);

        assert_eq!(recovery.next_packet(false, 0.0), PacketAction::Decode);
    }

    /// Queues packets 33 ms apart from `start` and returns the time of the last one.
    fn queue(recovery: &mut DecoderRecovery, packets: u32, start: Instant) -> Instant {
        for i in 0..packets {
            recovery.on_packet_queued(start + Duration::from_millis(33) * i);
        }
        start + Duration::from_millis(33) * packets.saturating_sub(1)
    }

    #[test]
    fn a_decoder_that_takes_packets_but_returns_no_frame_is_reloaded_then_given_up_on() {
        let mut recovery = DecoderRecovery::default();
        let mut now = Instant::now();
        let mut actions = Vec::new();
        for _ in 0..3 {
            now = queue(&mut recovery, 90, now);
            assert!(recovery.is_output_stalled(now));
            actions.push(recovery.on_output_stall());
        }

        assert_eq!(
            actions,
            [
                RecoveryAction::Reload { attempt: 1 },
                RecoveryAction::Reload { attempt: 2 },
                RecoveryAction::Fatal
            ]
        );
    }

    #[test]
    fn a_frame_restarts_the_stall_count() {
        let mut recovery = DecoderRecovery::default();
        let now = queue(&mut recovery, 90, Instant::now());

        recovery.on_frame_output();
        let now = queue(&mut recovery, 30, now);

        assert!(!recovery.is_output_stalled(now + Duration::from_secs(10)));
    }

    #[test]
    fn a_burst_of_packets_is_given_time_to_decode() {
        let mut recovery = DecoderRecovery::default();
        let now = Instant::now();
        for _ in 0..200 {
            recovery.on_packet_queued(now);
        }

        assert!(!recovery.is_output_stalled(now + Duration::from_millis(500)));
    }

    #[test]
    fn a_video_with_few_frames_is_not_a_stall() {
        let mut recovery = DecoderRecovery::default();
        let now = Instant::now();
        recovery.on_packet_queued(now);

        assert!(!recovery.is_output_stalled(now + Duration::from_secs(60)));
    }

    #[test]
    fn a_seek_restarts_the_stall_count() {
        let mut recovery = DecoderRecovery::default();
        let now = queue(&mut recovery, 90, Instant::now());

        recovery.on_flush();

        assert!(!recovery.is_output_stalled(now));
    }
}
