//! Profile-only IWC1 frame timeline on one CLOCK_MONOTONIC axis: helper submit
//! and send, GPU completion (signal timestamp of the exported acquire
//! sync_file), compositor latch, display present (present fence signal) and the
//! release of the buffer this frame displaced (previous release fence).
//! Enabled only with IOSWINE_METAL_PROFILE=1 or IOSWINE_CA_SCENE_TRACE=1; one
//! stderr write per window. Rows are emitted once the present fence resolves
//! (or is known missing), so a frame's line trails its completion by about one
//! frame. Nothing here waits: unsignaled fences are re-polled later.
#![cfg_attr(not(target_os = "android"), allow(dead_code))]
use std::{
    collections::VecDeque,
    fmt::Write as _,
    io::Write as _,
    os::fd::{AsRawFd, OwnedFd},
};

const WINDOW: usize = 32;
const KEEP: usize = 8;

pub(super) fn mono_ns() -> i64 {
    let mut t = libc::timespec {
        tv_sec: 0,
        tv_nsec: 0,
    };
    unsafe { libc::clock_gettime(libc::CLOCK_MONOTONIC, &mut t) };
    t.tv_sec as i64 * 1_000_000_000 + t.tv_nsec as i64
}

#[repr(C)]
struct SyncFileInfo {
    name: [u8; 32],
    status: i32,
    flags: u32,
    num_fences: u32,
    pad: u32,
    sync_fence_info: u64,
}
#[repr(C)]
#[derive(Clone, Copy)]
struct SyncFenceInfo {
    obj_name: [u8; 32],
    driver_name: [u8; 32],
    status: i32,
    flags: u32,
    timestamp_ns: u64,
}
// _IOWR('>', 4, struct sync_file_info)
const SYNC_IOC_FILE_INFO: u32 = (3 << 30) | ((std::mem::size_of::<SyncFileInfo>() as u32) << 16) | (0x3e << 8) | 4;

/// Latest signal timestamp of a sync_file: `Some(ns)` once every fence has
/// signaled, `None` while pending, `Some(-1)` on error.
pub(super) fn signal_ns(fd: &OwnedFd) -> Option<i64> {
    let mut fences = [SyncFenceInfo {
        obj_name: [0; 32],
        driver_name: [0; 32],
        status: 0,
        flags: 0,
        timestamp_ns: 0,
    }; 4];
    let mut info = SyncFileInfo {
        name: [0; 32],
        status: 0,
        flags: 0,
        num_fences: fences.len() as u32,
        pad: 0,
        sync_fence_info: fences.as_mut_ptr() as u64,
    };
    let rc = unsafe { libc::ioctl(fd.as_raw_fd(), SYNC_IOC_FILE_INFO as _, &mut info) };
    if rc != 0 || info.status < 0 {
        return Some(-1);
    }
    if info.status == 0 {
        return None;
    }
    let n = (info.num_fences as usize).min(fences.len());
    Some(
        fences[..n]
            .iter()
            .map(|f| f.timestamp_ns as i64)
            .max()
            .unwrap_or(0),
    )
}

#[derive(Default)]
struct Row {
    frame: u64,
    submit_ns: i64,
    sent_ns: i64,
    gpu: Option<OwnedFd>,
    gpu_ns: i64, // 0 = no acquire fence (already signalled at export)
    latch_ns: i64,
    present: Option<OwnedFd>,
    present_ns: i64,
    release: Option<OwnedFd>,
    release_ns: i64,
    completed: bool,
}

pub(super) struct Timeline {
    generation: u64,
    rows: VecDeque<Row>,
    out: String,
    lines: usize,
}

impl Timeline {
    pub(super) fn new(generation: u64) -> Self {
        Self {
            generation,
            rows: VecDeque::with_capacity(KEEP),
            out: String::new(),
            lines: 0,
        }
    }

    pub(super) fn sent(&mut self, frame: u64, submit_ns: i64, sent_ns: i64, gpu: Option<OwnedFd>) {
        self.rows.push_back(Row {
            frame,
            submit_ns,
            sent_ns,
            gpu,
            ..Default::default()
        });
        self.resolve(false);
    }

    pub(super) fn completed(
        &mut self,
        frame: u64,
        latch_ns: i64,
        present: Option<OwnedFd>,
        release: Option<OwnedFd>,
    ) {
        if let Some(r) = self.rows.iter_mut().find(|r| r.frame == frame) {
            r.latch_ns = latch_ns;
            r.present = present;
            r.release = release;
            r.completed = true;
        }
        self.resolve(false);
    }

    fn poll(r: &mut Row) {
        if let Some(fd) = &r.gpu {
            if let Some(ns) = signal_ns(fd) {
                r.gpu_ns = ns;
                r.gpu = None;
            }
        }
        if let Some(fd) = &r.present {
            if let Some(ns) = signal_ns(fd) {
                r.present_ns = ns;
                r.present = None;
            }
        }
        if let Some(fd) = &r.release {
            if let Some(ns) = signal_ns(fd) {
                r.release_ns = ns;
                r.release = None;
            }
        }
    }

    /// Emit rows in frame order once complete and resolved; `force` emits what
    /// is known (teardown). Too many unresolved rows are emitted as-is.
    fn resolve(&mut self, force: bool) {
        for r in self.rows.iter_mut() {
            Self::poll(r);
        }
        while let Some(r) = self.rows.front() {
            let ready = r.completed && r.gpu.is_none() && r.present.is_none() && r.release.is_none();
            if !(ready || force || self.rows.len() > KEEP) {
                break;
            }
            let r = self.rows.pop_front().unwrap();
            let _ = writeln!(
                self.out,
                "IWC1 timing generation={} frame={} submit_ns={} sent_ns={} gpu_ns={} latch_ns={} present_ns={} prev_release_ns={}",
                self.generation,
                r.frame,
                r.submit_ns,
                r.sent_ns,
                if r.gpu.is_some() { -2 } else { r.gpu_ns },
                if r.completed { r.latch_ns } else { -2 },
                if r.present.is_some() { -2 } else { r.present_ns },
                if r.release.is_some() { -2 } else { r.release_ns },
            );
            self.lines += 1;
        }
        if self.lines >= WINDOW || (force && self.lines != 0) {
            self.flush();
        }
    }

    fn flush(&mut self) {
        if !self.out.is_empty() {
            let _ = std::io::stderr().lock().write_all(self.out.as_bytes());
            self.out.clear();
        }
        self.lines = 0;
    }

    pub(super) fn finish(&mut self) {
        self.resolve(true);
    }

    #[cfg(test)]
    fn take_text(&mut self) -> String {
        self.lines = 0;
        std::mem::take(&mut self.out)
    }
}

impl Drop for Timeline {
    fn drop(&mut self) {
        self.finish();
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn ioctl_number_matches_linux_uapi() {
        assert_eq!(std::mem::size_of::<SyncFileInfo>(), 56);
        assert_eq!(std::mem::size_of::<SyncFenceInfo>(), 80);
        assert_eq!(SYNC_IOC_FILE_INFO, 0xC038_3E04);
    }

    #[test]
    fn rows_emit_in_order_after_completion_and_bound_unresolved() {
        let mut t = Timeline::new(7);
        t.sent(1, 10, 20, None);
        t.sent(2, 30, 40, None);
        assert!(t.take_text().is_empty());
        t.completed(2, 500, None, None);
        // frame 1 still awaits its completion: keep order
        assert!(t.take_text().is_empty());
        t.completed(1, 400, None, None);
        let text = t.take_text();
        assert_eq!(
            text,
            "IWC1 timing generation=7 frame=1 submit_ns=10 sent_ns=20 gpu_ns=0 latch_ns=400 present_ns=0 prev_release_ns=0\n\
             IWC1 timing generation=7 frame=2 submit_ns=30 sent_ns=40 gpu_ns=0 latch_ns=500 present_ns=0 prev_release_ns=0\n"
        );
        for f in 3..3 + KEEP as u64 + 1 {
            t.sent(f, 1, 2, None);
        }
        let text = t.take_text();
        assert!(text.starts_with("IWC1 timing generation=7 frame=3 submit_ns=1 sent_ns=2 gpu_ns=0 latch_ns=-2"));
        t.finish();
        assert!(t.rows.is_empty());
    }

    #[test]
    fn non_sync_file_reports_error_not_pending() {
        let (a, _b) = std::os::unix::net::UnixStream::pair().unwrap();
        let fd: OwnedFd = a.into();
        assert_eq!(signal_ns(&fd), Some(-1));
    }
}
