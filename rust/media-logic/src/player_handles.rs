//! Handle bookkeeping for concurrent players (#48, minimum multi-screen of Phase 0.6).
//!
//! The bridge keeps a fixed table of `MAX_PLAYERS` playback controllers indexed by a `u32`
//! handle. Handle 0 is the primary player: it is always allocated, because every `extern "C"`
//! playback function that predates handles acts on it implicitly. Only the remaining slots
//! are handed out and returned, so a second screen gets handle 1 and a third request fails.

pub const MAX_PLAYERS: usize = 2;
pub const PRIMARY_HANDLE: u32 = 0;
/// Returned over the C ABI when no slot is free.
pub const INVALID_HANDLE: u32 = u32::MAX;

/// Table index for `handle`, or `None` when it is out of range.
pub fn slot_index(handle: u32) -> Option<usize> {
    let index = usize::try_from(handle).ok()?;
    (index < MAX_PLAYERS).then_some(index)
}

#[derive(Debug)]
pub struct PlayerHandles {
    allocated: [bool; MAX_PLAYERS],
}

impl Default for PlayerHandles {
    fn default() -> Self {
        Self::new()
    }
}

impl PlayerHandles {
    pub fn new() -> Self {
        let mut allocated = [false; MAX_PLAYERS];
        allocated[PRIMARY_HANDLE as usize] = true;
        Self { allocated }
    }

    /// Lowest free handle, or `None` when every slot is taken.
    pub fn allocate(&mut self) -> Option<u32> {
        let index = self.allocated.iter().position(|in_use| !in_use)?;
        self.allocated[index] = true;
        u32::try_from(index).ok()
    }

    /// Returns `false` (and changes nothing) for the primary handle, an out-of-range handle or
    /// one that is not allocated.
    pub fn free(&mut self, handle: u32) -> bool {
        if handle == PRIMARY_HANDLE {
            return false;
        }
        match slot_index(handle) {
            Some(index) if self.allocated[index] => {
                self.allocated[index] = false;
                true
            }
            _ => false,
        }
    }

    pub fn is_allocated(&self, handle: u32) -> bool {
        slot_index(handle).is_some_and(|index| self.allocated[index])
    }

    pub fn allocated_count(&self) -> usize {
        self.allocated.iter().filter(|in_use| **in_use).count()
    }

    /// Frees every handle except the primary one (process reuse, see `reset_process_state`).
    pub fn reset(&mut self) {
        *self = Self::new();
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn primary_handle_is_allocated_from_the_start() {
        let handles = PlayerHandles::new();
        assert!(handles.is_allocated(PRIMARY_HANDLE));
        assert_eq!(handles.allocated_count(), 1);
    }

    #[test]
    fn second_player_gets_handle_one_and_a_third_allocation_fails() {
        let mut handles = PlayerHandles::new();
        assert_eq!(handles.allocate(), Some(1));
        assert_eq!(handles.allocate(), None);
        assert_eq!(handles.allocated_count(), MAX_PLAYERS);
    }

    #[test]
    fn freeing_a_handle_lets_the_next_allocation_reuse_its_slot() {
        let mut handles = PlayerHandles::new();
        let second = handles.allocate().unwrap();
        assert!(handles.free(second));
        assert!(!handles.is_allocated(second));
        assert_eq!(handles.allocate(), Some(second));
    }

    #[test]
    fn primary_handle_cannot_be_freed() {
        let mut handles = PlayerHandles::new();
        assert!(!handles.free(PRIMARY_HANDLE));
        assert!(handles.is_allocated(PRIMARY_HANDLE));
        assert_eq!(handles.allocate(), Some(1));
    }

    #[test]
    fn freeing_an_unallocated_or_out_of_range_handle_is_refused() {
        let mut handles = PlayerHandles::new();
        assert!(!handles.free(1));
        assert!(!handles.free(MAX_PLAYERS as u32));
        assert!(!handles.free(INVALID_HANDLE));
        handles.allocate();
        assert!(handles.free(1));
        assert!(!handles.free(1));
    }

    #[test]
    fn reset_frees_every_secondary_handle() {
        let mut handles = PlayerHandles::new();
        handles.allocate();
        handles.reset();
        assert_eq!(handles.allocated_count(), 1);
        assert_eq!(handles.allocate(), Some(1));
    }

    #[test]
    fn slot_index_rejects_handles_outside_the_table() {
        assert_eq!(slot_index(0), Some(0));
        assert_eq!(slot_index(1), Some(1));
        assert_eq!(slot_index(2), None);
        assert_eq!(slot_index(INVALID_HANDLE), None);
    }
}
