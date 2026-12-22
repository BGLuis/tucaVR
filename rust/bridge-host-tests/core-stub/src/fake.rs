//! What the tests read back, and the gate that keeps a controller busy.

use std::sync::{Condvar, Mutex};

static CALLS: Mutex<Vec<String>> = Mutex::new(Vec::new());
static LOGS: Mutex<Vec<(i32, String)>> = Mutex::new(Vec::new());
static GATE: (Mutex<Gate>, Condvar) = (
    Mutex::new(Gate {
        closed: false,
        passes: 0,
    }),
    Condvar::new(),
);

struct Gate {
    closed: bool,
    passes: u32,
}

pub(crate) fn record(call: String) {
    CALLS.lock().unwrap().push(call);
}

pub(crate) fn record_log(level: i32, msg: &str) {
    LOGS.lock().unwrap().push((level, msg.to_string()));
}

pub fn calls() -> Vec<String> {
    CALLS.lock().unwrap().clone()
}

pub fn logs() -> Vec<(i32, String)> {
    LOGS.lock().unwrap().clone()
}

pub fn clear() {
    CALLS.lock().unwrap().clear();
    LOGS.lock().unwrap().clear();
}

/// While closed, loading a path that contains `gate` blocks inside `load_at`, so the bridge's
/// controller lock stays taken as it does during a slow network open. Stopping a source whose
/// path contains `held` blocks the same way.
pub fn close_gate() {
    *GATE.0.lock().unwrap() = Gate {
        closed: true,
        passes: 0,
    };
}

/// Lets a single load or stop through the closed gate.
pub fn pass_gate() {
    GATE.0.lock().unwrap().passes += 1;
    GATE.1.notify_all();
}

pub fn open_gate() {
    GATE.0.lock().unwrap().closed = false;
    GATE.1.notify_all();
}

pub(crate) fn wait_gate() {
    let gate = GATE.0.lock().unwrap();
    let mut gate = GATE
        .1
        .wait_while(gate, |gate| gate.closed && gate.passes == 0)
        .unwrap();
    gate.passes = gate.passes.saturating_sub(1);
}
