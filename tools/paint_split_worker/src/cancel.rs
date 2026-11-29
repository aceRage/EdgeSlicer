// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright the EdgeSlicer contributors.
//! Cooperative cancel (design 1.3 `cancel`). The worker runs one request at a time, so one process-wide flag is
//! enough: `serve` sets it when a `cancel` for the running generation arrives and clears it before the next request.
//! The field loops and the one-pass booleans check it at their stage boundaries. The client's backstop is a kill
//! (3 s without an answer).
use std::sync::atomic::{AtomicBool, Ordering};

static CANCEL: AtomicBool = AtomicBool::new(false);

#[inline]
pub fn requested() -> bool {
    CANCEL.load(Ordering::Relaxed)
}

pub fn set() {
    CANCEL.store(true, Ordering::Relaxed);
}

pub fn clear() {
    CANCEL.store(false, Ordering::Relaxed);
}
