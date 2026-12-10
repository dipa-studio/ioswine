//! Bounded host-clock observations at the scanout boundary.
//! Samples are keyed by IWC1 generation/frame, never interpreted as presents.
use std::{fmt::Write as _, io::Write as _, time::Instant};

const WINDOW: usize = 64;

struct Row {
    frame: u64,
    previous: u64,
    path: char,
    readback: bool,
    entry_us: u64,
    prev_gpu_wait: u64,
    presenter_credit: u64,
    us: [u64; 4], // combined wait, record/submit/export, send, current GPU
    interval: Option<u64>,
    gap: Option<u64>,
}

pub(super) struct Profile {
    generation: u64,
    renderer: String,
    size: [u32; 2],
    origin: Instant,
    previous: Option<(Instant, Instant)>,
    rows: Vec<Row>,
}

impl Profile {
    #[cfg(target_os = "android")]
    pub(super) fn from_env(generation: u64, renderer: &str, size: [u32; 2]) -> Option<Self> {
        ["IOSWINE_SCANOUT_PROFILE", "IOSWINE_CA_SCENE_TRACE"]
            .iter()
            .any(|key| std::env::var_os(key).as_deref() == Some("1".as_ref()))
            .then(|| Self::new(generation, renderer, size))
    }

    fn new(generation: u64, renderer: &str, size: [u32; 2]) -> Self {
        Self {
            generation,
            renderer: renderer.to_owned(),
            size,
            origin: Instant::now(),
            previous: None,
            rows: Vec::with_capacity(WINDOW),
        }
    }

    pub(super) fn record(
        &mut self,
        frame: u64,
        previous: u64,
        path: char,
        readback: bool,
        first: [Instant; 6],
        done: Instant,
    ) {
        let [entry, prev_gpu_done, retired, recorded, sent, waiting] = first;
        let elapsed = |a: Instant, b: Instant| b.duration_since(a).as_micros() as u64;
        self.rows.push(Row {
            frame,
            previous,
            path,
            readback,
            entry_us: elapsed(self.origin, entry),
            prev_gpu_wait: elapsed(entry, prev_gpu_done),
            presenter_credit: elapsed(prev_gpu_done, retired),
            us: [
                elapsed(entry, retired),
                elapsed(retired, recorded),
                elapsed(recorded, sent),
                elapsed(waiting, done),
            ],
            interval: self.previous.map(|(start, _)| elapsed(start, entry)),
            gap: self.previous.map(|(_, end)| elapsed(end, entry)),
        });
        self.previous = Some((entry, done));
        if self.rows.len() == WINDOW {
            self.flush("window");
        }
    }

    // One write per window, including a final partial window on teardown.
    // Every row is kept: offline quantiles and interval correlations need no sampling assumptions.
    fn line(&self, reason: &str) -> String {
        let mut line = format!(
            "AHB_QUEUE generation={} size={}x{} renderer={:?} reason={} count={} units=us ",
            self.generation,
            self.size[0],
            self.size[1],
            self.renderer,
            reason,
            self.rows.len()
        );
        line.push_str("fields=frame,prev,path,read,entry,credit,record_submit,send,gpu_wait,interval,gap rows=");
        let mut sums = [0u64; 4];
        let (mut gaps, mut intervals, mut pairs) = (0u64, 0u64, 0u64);
        for (i, r) in self.rows.iter().enumerate() {
            if i != 0 {
                line.push(';');
            }
            let [credit, record, send, gpu] = r.us;
            let _ = write!(
                line,
                "{},{},{},{},{},{credit},{record},{send},{gpu},",
                r.frame,
                r.previous,
                r.path,
                u8::from(r.readback),
                r.entry_us
            );
            if let (Some(interval), Some(gap)) = (r.interval, r.gap) {
                let _ = write!(line, "{interval},{gap}");
                intervals += interval;
                gaps += gap;
                pairs += 1;
            } else {
                line.push_str("-,-");
            }
            for (sum, us) in sums.iter_mut().zip(r.us) {
                *sum += us;
            }
        }
        let means = sums.map(|n| n / self.rows.len() as u64);
        let _ = write!(
            line,
            " mean_credit_record_send_gpu={},{},{},{}",
            means[0], means[1], means[2], means[3]
        );
        if pairs != 0 {
            let _ = write!(
                line,
                " mean_interval_gap={},{}",
                intervals / pairs,
                gaps / pairs
            );
        }
        // The paced probe parses AHB_QUEUE with a full-line match. Emit the split
        // separately so previously recorded runs and existing analysis stay comparable.
        let _ = write!(line, "\nAHB_QUEUE_WAITS generation={} units=us fields=frame,prev_gpu_wait,presenter_credit rows=", self.generation);
        for (i, r) in self.rows.iter().enumerate() {
            if i != 0 {
                line.push(';');
            }
            let _ = write!(
                line,
                "{},{},{}",
                r.frame, r.prev_gpu_wait, r.presenter_credit
            );
        }
        line.push('\n');
        line
    }
    pub(super) fn flush(&mut self, reason: &str) {
        if !self.rows.is_empty() {
            let _ = std::io::stderr()
                .lock()
                .write_all(self.line(reason).as_bytes());
            self.rows.clear();
        }
    }
}
impl Drop for Profile {
    fn drop(&mut self) {
        self.flush("close");
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::time::Duration;
    #[test]
    fn credit_and_caller_gap_are_disjoint_and_survive_window_boundaries() {
        let mut p = Profile::new(712, "test gpu", [720, 1280]);
        let origin = p.origin;
        let times = |start: u64| {
            [0, 7, 15, 19, 22, 23].map(|us| origin + Duration::from_micros(start + us))
        };
        p.record(
            1,
            0,
            'M',
            false,
            times(1),
            origin + Duration::from_micros(26),
        );
        assert!(p.line("test").contains("1,0,M,0,1,15,4,3,2,-,-"));
        p.rows.clear(); // as after a window flush, without writing stderr from the test
        p.record(
            2,
            1,
            'L',
            true,
            times(40),
            origin + Duration::from_micros(65),
        );
        let line = p.line("drain");
        assert!(line.contains("generation=712 size=720x1280"));
        assert!(line.contains("2,1,L,1,40,15,4,3,2,39,14"));
        assert!(line.contains("mean_credit_record_send_gpu=15,4,3,2 mean_interval_gap=39,14"));
        assert!(line.contains("AHB_QUEUE_WAITS generation=712 units=us fields=frame,prev_gpu_wait,presenter_credit rows=2,7,8\n"));
        p.rows.clear();
    }
}
