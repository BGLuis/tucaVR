//! What the tests read back, and the gate that keeps a controller busy.

use std::sync::{Condvar, Mutex};

static CALLS: Mutex<Vec<String>> = Mutex::new(Vec::new());
static LOGS: Mutex<Vec<(i32, String)>> = Mutex::new(Vec::new());
static GATE: (Mutex<bool>, Condvar) = (Mutex::new(false), Condvar::new());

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
/// controller lock stays taken as it does during a slow network open.
pub fn close_gate() {
    *GATE.0.lock().unwrap() = true;
}

pub fn open_gate() {
    *GATE.0.lock().unwrap() = false;
    GATE.1.notify_all();
}

pub(crate) fn wait_gate() {
    let closed = GATE.0.lock().unwrap();
    drop(GATE.1.wait_while(closed, |closed| *closed).unwrap());
}
