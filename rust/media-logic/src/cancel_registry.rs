//! Maps the `u64` cancel tokens Kotlin hands across JNI to the `InterruptHandle` of the blocking
//! call they belong to (thumbnail probes, folder scans).
//!
//! A JNI call cannot observe coroutine cancellation, so Kotlin sends the token through a second
//! JNI call that can arrive before the work starts, while it runs, or after it ended. The registry
//! turns the first two into a stop of the running work and keeps the third from piling up: a token
//! cancelled while nothing is registered under it is remembered only for `ttl`, then purged.

use std::collections::HashMap;
use std::sync::{Mutex, MutexGuard, PoisonError};
use std::time::{Duration, Instant};

use crate::session::InterruptHandle;

/// Token value meaning "this call cannot be cancelled".
pub const NO_CANCEL_TOKEN: u64 = 0;

enum Entry {
    Active(InterruptHandle),
    CancelledBeforeStart(Instant),
}

pub struct CancelRegistry {
    entries: Mutex<HashMap<u64, Entry>>,
    ttl: Duration,
}

impl CancelRegistry {
    /// `ttl` bounds how long a cancellation that arrived before its work started is honoured.
    pub fn new(ttl: Duration) -> Self {
        Self {
            entries: Mutex::new(HashMap::new()),
            ttl,
        }
    }

    fn lock(&self) -> MutexGuard<'_, HashMap<u64, Entry>> {
        self.entries.lock().unwrap_or_else(PoisonError::into_inner)
    }

    fn purge_expired(&self, entries: &mut HashMap<u64, Entry>, now: Instant) {
        entries.retain(|_, entry| match entry {
            Entry::Active(_) => true,
            Entry::CancelledBeforeStart(at) => now.duration_since(*at) < self.ttl,
        });
    }

    /// Stops the work registered under `token`, or remembers the cancellation for a `register`
    /// that has not happened yet.
    pub fn cancel(&self, token: u64) {
        self.cancel_at(token, Instant::now());
    }

    fn cancel_at(&self, token: u64, now: Instant) {
        if token == NO_CANCEL_TOKEN {
            return;
        }
        let mut entries = self.lock();
        self.purge_expired(&mut entries, now);
        match entries.get(&token) {
            Some(Entry::Active(handle)) => handle.trigger_stop(),
            Some(Entry::CancelledBeforeStart(_)) => {}
            None => {
                entries.insert(token, Entry::CancelledBeforeStart(now));
            }
        }
    }

    /// Registers the work about to run under `token`. The returned guard's handle is already
    /// stopped when the token was cancelled before this call; dropping the guard unregisters it.
    pub fn register(&self, token: u64) -> CancelGuard<'_> {
        self.register_at(token, Instant::now())
    }

    fn register_at(&self, token: u64, now: Instant) -> CancelGuard<'_> {
        let handle = InterruptHandle::new();
        if token == NO_CANCEL_TOKEN {
            return CancelGuard {
                registry: None,
                token,
                handle,
            };
        }
        let mut entries = self.lock();
        self.purge_expired(&mut entries, now);
        if let Some(Entry::CancelledBeforeStart(_)) = entries.get(&token) {
            handle.trigger_stop();
        }
        entries.insert(token, Entry::Active(handle.clone()));
        CancelGuard {
            registry: Some(self),
            token,
            handle,
        }
    }

    fn unregister(&self, token: u64, now: Instant) {
        let mut entries = self.lock();
        entries.remove(&token);
        self.purge_expired(&mut entries, now);
    }

    #[cfg(test)]
    fn len(&self) -> usize {
        self.lock().len()
    }
}

pub struct CancelGuard<'a> {
    registry: Option<&'a CancelRegistry>,
    token: u64,
    handle: InterruptHandle,
}

impl CancelGuard<'_> {
    pub fn handle(&self) -> &InterruptHandle {
        &self.handle
    }

    pub fn is_cancelled(&self) -> bool {
        self.handle.is_stopped()
    }
}

impl Drop for CancelGuard<'_> {
    fn drop(&mut self) {
        if let Some(registry) = self.registry {
            registry.unregister(self.token, Instant::now());
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const TTL: Duration = Duration::from_secs(60);

    #[test]
    fn cancelling_registered_work_stops_its_handle() {
        let registry = CancelRegistry::new(TTL);
        let guard = registry.register(7);
        assert!(!guard.is_cancelled());
        registry.cancel(7);
        assert!(guard.is_cancelled());
        assert!(guard.handle().is_interrupted());
    }

    #[test]
    fn a_cancel_that_arrives_before_register_stops_the_work_at_start() {
        let registry = CancelRegistry::new(TTL);
        registry.cancel(7);
        let guard = registry.register(7);
        assert!(guard.is_cancelled());
    }

    #[test]
    fn finished_work_leaves_no_entry_behind() {
        let registry = CancelRegistry::new(TTL);
        registry.cancel(1);
        drop(registry.register(1));
        drop(registry.register(2));
        assert_eq!(registry.len(), 0);
    }

    // Kotlin cancels the job after the session was closed (its completion handler runs after the
    // `finally`), and for jobs cancelled while waiting for a permit that never reach Rust at all.
    // Those tokens never get a `register`, so they must expire instead of growing the map forever.
    #[test]
    fn cancels_for_work_that_never_registers_expire_after_the_ttl() {
        let registry = CancelRegistry::new(TTL);
        let t0 = Instant::now();
        for token in 1..=1000 {
            registry.cancel_at(token, t0);
        }
        assert_eq!(registry.len(), 1000);

        registry.cancel_at(5000, t0 + TTL);
        assert_eq!(
            registry.len(),
            1,
            "only the fresh cancel is still remembered"
        );

        drop(registry.register_at(6000, t0 + TTL * 3));
        assert_eq!(registry.len(), 0);
    }

    #[test]
    fn an_expired_early_cancel_no_longer_stops_new_work() {
        let registry = CancelRegistry::new(TTL);
        let t0 = Instant::now();
        registry.cancel_at(9, t0);
        let guard = registry.register_at(9, t0 + TTL);
        assert!(!guard.is_cancelled());
    }

    #[test]
    fn active_work_is_never_purged() {
        let registry = CancelRegistry::new(TTL);
        let t0 = Instant::now();
        let guard = registry.register_at(3, t0);
        registry.cancel_at(4, t0 + TTL * 10);
        registry.cancel_at(3, t0 + TTL * 10);
        assert!(guard.is_cancelled());
    }

    #[test]
    fn the_zero_token_is_never_cancelled_nor_stored() {
        let registry = CancelRegistry::new(TTL);
        registry.cancel(NO_CANCEL_TOKEN);
        let guard = registry.register(NO_CANCEL_TOKEN);
        registry.cancel(NO_CANCEL_TOKEN);
        assert!(!guard.is_cancelled());
        assert_eq!(registry.len(), 0);
    }
}
