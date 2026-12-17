// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright the EdgeSlicer contributors.
//! The stage the running request is in, for the `progress` heartbeat (design 1.3): `serve` reports it at least every
//! second while a request runs. One request runs at a time, so one process-wide slot is enough.
use std::sync::Mutex;

static STAGE: Mutex<(&'static str, i32, f64)> = Mutex::new(("idle", -1, 0.));

pub fn set(stage: &'static str, index: i32, fraction: f64) {
    if let Ok(mut s) = STAGE.lock() {
        *s = (stage, index, fraction);
    }
}

pub fn get() -> (&'static str, i32, f64) {
    STAGE.lock().map(|s| *s).unwrap_or(("unknown", -1, 0.))
}
