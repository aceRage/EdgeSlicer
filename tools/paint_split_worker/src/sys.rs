// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright the EdgeSlicer contributors.
//! Process-level helpers: the peak working set (Windows) and the panic hook (design D12: the panic and its backtrace
//! go to stderr, which the client copies into the EdgeSlicer log).

#[repr(C)]
#[allow(non_snake_case)]
struct ProcessMemoryCounters {
    cb: u32,
    PageFaultCount: u32,
    PeakWorkingSetSize: usize,
    WorkingSetSize: usize,
    QuotaPeakPagedPoolUsage: usize,
    QuotaPagedPoolUsage: usize,
    QuotaPeakNonPagedPoolUsage: usize,
    QuotaNonPagedPoolUsage: usize,
    PagefileUsage: usize,
    PeakPagefileUsage: usize,
}

#[cfg(windows)]
#[link(name = "kernel32")]
extern "system" {
    fn GetCurrentProcess() -> *mut std::ffi::c_void;
    fn K32GetProcessMemoryInfo(h: *mut std::ffi::c_void, pmc: *mut ProcessMemoryCounters, cb: u32) -> i32;
}

pub fn peak_rss_mb() -> f64 {
    #[cfg(windows)]
    unsafe {
        let mut p: ProcessMemoryCounters = std::mem::zeroed();
        p.cb = std::mem::size_of::<ProcessMemoryCounters>() as u32;
        if K32GetProcessMemoryInfo(GetCurrentProcess(), &mut p, p.cb) != 0 {
            return p.PeakWorkingSetSize as f64 / (1024. * 1024.);
        }
    }
    0.
}

/// Every panic, on any thread, is written to stderr with a backtrace before the default handling.
pub fn install_panic_hook() {
    std::panic::set_hook(Box::new(|info| {
        let bt = std::backtrace::Backtrace::force_capture();
        eprintln!("edgeslicer-paint-split: PANIC: {info}\n{bt}");
    }));
}
