//! Bounded recovery for a hardware video decoder that starts failing mid-stream (#179).
//!
//! In synchronous mode the NDK gives no action code with a failed queue or dequeue
//! (`AMediaCodecActionCode_isRecoverable`/`isTransient` only reach the asynchronous error
//! callback), so the caller cannot tell a transient error from a fatal one. Deleting and
//! recreating the codec is the one action valid for every class, so a run of consecutive errors
//! triggers a reload, and a fixed number of reloads per session keeps a decoder that fails on
//! every attempt from reloading forever.
//!
//! Zero I/O: tested with `cargo test -p media-logic decoder_recovery`.

use std::time::Duration;

/// Errors in a row, with no success between them, that trigger a reload. A starting value: which
/// errors the Quest 3 decoder raises on corrupt input has not been observed yet.
pub const CONSECUTIVE_ERRORS_BEFORE_RELOAD: u32 = 3;

/// Reloads allowed per playback session, one load of a file: seeks and the loop back to the start
/// at the end of the file keep the count, so a region that breaks the decoder on every pass ends
/// playback on the third pass instead of reloading forever. The next run of errors is fatal.
pub const MAX_RELOADS_PER_SESSION: u32 = 2;

/// How long the decoder may keep refusing input before that counts as one error, so a codec that
/// wedges without raising one still reaches a reload. A starting value: the Quest 3 decodes 8K
/// HEVC at about 50 fps, about 20 ms a frame, so two seconds is far past normal backpressure.
pub const INPUT_STALL_TIMEOUT: Duration = Duration::from_secs(2);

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

/// Recovery state of one playback session's video decoder.
#[derive(Debug, Default)]
pub struct DecoderRecovery {
    consecutive_errors: u32,
    reloads: u32,
    awaiting_keyframe: bool,
}

impl DecoderRecovery {
    /// A packet was queued or a frame came out of the decoder.
    pub fn on_success(&mut self) {
        self.consecutive_errors = 0;
    }

    /// A queue or dequeue call failed.
    pub fn on_error(&mut self) -> RecoveryAction {
        self.consecutive_errors += 1;
        if self.consecutive_errors < CONSECUTIVE_ERRORS_BEFORE_RELOAD {
            return RecoveryAction::Continue;
        }
        self.consecutive_errors = 0;
        if self.reloads >= MAX_RELOADS_PER_SESSION {
            return RecoveryAction::Fatal;
        }
        self.reloads += 1;
        self.awaiting_keyframe = true;
        RecoveryAction::Reload {
            attempt: self.reloads,
        }
    }

    /// Whether a packet goes to the decoder. A recreated decoder has no reference frames, so
    /// packets are dropped until the next keyframe. Resuming there instead of seeking back to the
    /// previous keyframe skips the region that broke the decoder rather than decoding it again.
    pub fn accept_packet(&mut self, is_key: bool) -> bool {
        if is_key {
            self.awaiting_keyframe = false;
        }
        !self.awaiting_keyframe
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
        recovery.on_success();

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
        recovery.on_success();

        assert_eq!(fail(&mut recovery, 3), RecoveryAction::Fatal);
    }

    #[test]
    fn packets_pass_before_any_reload() {
        let mut recovery = DecoderRecovery::default();

        assert!(recovery.accept_packet(false));
        assert!(recovery.accept_packet(true));
    }

    #[test]
    fn after_a_reload_packets_are_dropped_until_a_keyframe() {
        let mut recovery = DecoderRecovery::default();
        fail(&mut recovery, 3);

        assert!(!recovery.accept_packet(false));
        assert!(!recovery.accept_packet(false));
        assert!(recovery.accept_packet(true));
        assert!(recovery.accept_packet(false));
    }

    #[test]
    fn errors_below_the_threshold_do_not_drop_packets() {
        let mut recovery = DecoderRecovery::default();
        fail(&mut recovery, 2);

        assert!(recovery.accept_packet(false));
    }
}
