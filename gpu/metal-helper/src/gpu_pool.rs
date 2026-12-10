//! One Vulkan device per helper process. Opening the HAL, instance and device
//! costs tens of milliseconds and every guest CA reset (drain, close, HELLO)
//! used to repeat it. A session that ends returns its idle `Gpu` here; the next
//! HELLO adopts it, so only per-session objects (textures, painter, scanout
//! slots) are re-created. Concurrent sessions still open their own device; at
//! most one spare is kept.
use crate::gpu::Gpu;
use crate::Result;
use std::sync::{Condvar, Mutex};
use std::time::{Duration, Instant};

/// Wait this long at HELLO for a closing session to hand its device over.
const HANDOVER: Duration = Duration::from_millis(300);
/// Grace for a predecessor whose thread has not yet observed its EOF.
const NOTICE: Duration = Duration::from_millis(15);

// SAFETY: a parked Gpu has no live clone of its internal `Rc`s (upload pages)
// or mapped pointers outside itself: every session object referencing it was
// dropped on the owning thread before `park`, and the Mutex orders that thread's
// accesses before the adopting thread's. Vulkan handles are externally
// synchronized by single ownership.
struct Parked(Gpu);
unsafe impl Send for Parked {}

#[derive(Default)]
struct State {
    spare: Option<Parked>,
    owners: usize,  // sessions holding a device
    closing: usize, // of which: ending and about to park
}

pub(crate) struct Pool {
    state: Mutex<State>,
    parked: Condvar,
}

pub(crate) static POOL: Pool = Pool::new();

pub(crate) struct Adopted {
    pub gpu: Gpu,
    pub reused: bool,
}

impl Pool {
    pub(crate) const fn new() -> Self {
        Self {
            state: Mutex::new(State {
                spare: None,
                owners: 0,
                closing: 0,
            }),
            parked: Condvar::new(),
        }
    }

    fn lock(&self) -> std::sync::MutexGuard<'_, State> {
        self.state.lock().unwrap_or_else(|e| e.into_inner())
    }

    /// Adopt the spare device, waiting briefly for a session that is closing.
    pub(crate) fn take(&self, open: impl FnOnce() -> Result<Gpu>) -> Result<Adopted> {
        let start = Instant::now();
        let mut s = self.lock();
        loop {
            if let Some(Parked(gpu)) = s.spare.take() {
                s.owners += 1;
                return Ok(Adopted { gpu, reused: true });
            }
            let waited = start.elapsed();
            let limit = if s.closing != 0 { HANDOVER } else if s.owners != 0 { NOTICE } else { Duration::ZERO };
            if waited >= limit {
                break;
            }
            s = self
                .parked
                .wait_timeout(s, limit - waited)
                .unwrap_or_else(|e| e.into_inner())
                .0;
        }
        s.owners += 1;
        drop(s);
        match open() {
            Ok(gpu) => Ok(Adopted { gpu, reused: false }),
            Err(e) => {
                self.lock().owners -= 1;
                self.parked.notify_all();
                Err(e)
            }
        }
    }

    /// The owning session is ending; a HELLO arriving now should wait for it.
    pub(crate) fn closing(&self) {
        self.lock().closing += 1;
        self.parked.notify_all();
    }

    /// Return a device whose session objects are all dropped. A device that
    /// cannot be idled (lost) or a surplus one is destroyed here instead.
    pub(crate) fn park(&self, gpu: Gpu, announced: bool) {
        let healthy = gpu.reset_for_reuse();
        let mut s = self.lock();
        s.owners -= 1;
        if announced {
            s.closing -= 1;
        }
        let surplus = match healthy {
            Ok(()) if s.spare.is_none() => {
                s.spare = Some(Parked(gpu));
                None
            }
            Ok(()) => Some(gpu),
            Err(e) => {
                eprintln!("IWM1 device not reusable: {e}");
                Some(gpu)
            }
        };
        drop(s);
        self.parked.notify_all();
        drop(surplus);
    }

    #[cfg(test)]
    fn counts(&self) -> (bool, usize, usize) {
        let s = self.lock();
        (s.spare.is_some(), s.owners, s.closing)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::Arc;

    #[test]
    fn device_is_reused_across_sequential_sessions_and_handed_over_while_closing() -> Result<()> {
        let pool = Arc::new(Pool::new());
        let opens = Arc::new(std::sync::atomic::AtomicUsize::new(0));
        let open = {
            let opens = opens.clone();
            move || {
                opens.fetch_add(1, std::sync::atomic::Ordering::SeqCst);
                Gpu::open()
            }
        };
        let a = pool.take(open.clone())?;
        assert!(!a.reused);
        let identity = a.gpu.identity.clone();
        pool.park(a.gpu, false);
        assert_eq!(pool.counts(), (true, 0, 0));
        let b = pool.take(open.clone())?;
        assert!(b.reused && b.gpu.identity == identity);
        // A second concurrent session gets its own device after the short notice.
        let t = Instant::now();
        let c = pool.take(open.clone())?;
        assert!(!c.reused && t.elapsed() >= NOTICE);
        assert_eq!(opens.load(std::sync::atomic::Ordering::SeqCst), 2);
        // Handover: the next HELLO waits for a closing owner on another thread.
        pool.closing();
        let closer = {
            let pool = pool.clone();
            let gpu = Parked(b.gpu);
            std::thread::spawn(move || {
                let gpu = gpu;
                std::thread::sleep(Duration::from_millis(40));
                pool.park(gpu.0, true);
            })
        };
        let d = pool.take(open.clone())?;
        closer.join().unwrap();
        assert!(d.reused);
        assert_eq!(opens.load(std::sync::atomic::Ordering::SeqCst), 2);
        // Only one spare survives; the surplus is destroyed.
        pool.park(c.gpu, false);
        pool.park(d.gpu, false);
        assert_eq!(pool.counts(), (true, 0, 0));
        Ok(())
    }
}
