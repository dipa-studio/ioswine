//! Lightweight per-stage GPU helper profiler for Gate 3 scanout FPS analysis.
//! Gated on `IOSWINE_METAL_PROFILE=1` so the default path incurs zero clock reads.
use std::{
    fmt::Write as _,
    io::Write as _,
};

const FLUSH_WINDOW: usize = 32;

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct SubmitTiming {
    pub acquire_us: u64,
    pub submit_us: u64,
    pub retire_us: u64,
    pub record_us: u64,
}

impl SubmitTiming {
    #[cfg(any(target_os = "android", test))]
    pub fn scanout(marks: [std::time::Instant; 5], retired_frame: bool) -> Self {
        let [entry, before_retire, after_retire, acquired, recorded] = marks;
        let record_us = recorded.duration_since(acquired).as_micros() as u64;
        Self {
            acquire_us: acquired.duration_since(entry).as_micros() as u64,
            retire_us: if retired_frame {
                after_retire.duration_since(before_retire).as_micros() as u64
            } else {
                0
            },
            record_us,
            submit_us: record_us, // keep the existing scanout submit_us definition
        }
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct BackdropDeltas {
    pub hits: u32,
    pub misses: u32,
    pub fallbacks: u32,
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct StageSample {
    pub frame: u64,
    pub uploads: u32,
    pub upload_us: u64,
    pub decode_us: u64,
    pub acquire_us: u64,
    pub submit_us: u64,
    pub total_us: u64,
    pub retire_us: u64,
    pub record_us: u64,
    pub bd_hit: u32,
    pub bd_miss: u32,
    pub bd_fb: u32,
}

impl std::fmt::Display for StageSample {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(
            f,
            "[iwm-prof] frame={} uploads={} upload_us={} decode_us={} acquire_us={} submit_us={} total_us={} retire_us={} record_us={} bd_hit={} bd_miss={} bd_fb={}",
            self.frame,
            self.uploads,
            self.upload_us,
            self.decode_us,
            self.acquire_us,
            self.submit_us,
            self.total_us,
            self.retire_us,
            self.record_us,
            self.bd_hit,
            self.bd_miss,
            self.bd_fb
        )
    }
}

#[cfg(test)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct QuantilesUs {
    pub count: usize,
    pub p50: u64,
    pub p95: u64,
    pub max: u64,
    pub mean: u64,
}

#[cfg(test)]
impl QuantilesUs {
    pub fn from_samples(values: &[u64]) -> Self {
        if values.is_empty() {
            return Self::default();
        }
        let mut sorted = values.to_vec();
        sorted.sort_unstable();
        let n = sorted.len();
        let sum: u128 = sorted.iter().map(|&v| u128::from(v)).sum();
        let idx = |pct: usize| -> usize { ((n - 1) * pct + 50) / 100 };
        Self {
            count: n,
            p50: sorted[idx(50)],
            p95: sorted[idx(95)],
            max: sorted[n - 1],
            mean: (sum / n as u128) as u64,
        }
    }
}

#[cfg(test)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct StageSummary {
    pub frames: usize,
    pub total_uploads: u64,
    pub upload_us: QuantilesUs,
    pub decode_us: QuantilesUs,
    pub acquire_us: QuantilesUs,
    pub submit_us: QuantilesUs,
    pub total_us: QuantilesUs,
    pub retire_us: QuantilesUs,
    pub record_us: QuantilesUs,
}

#[cfg(test)]
impl StageSummary {
    pub fn compute(samples: &[StageSample]) -> Self {
        if samples.is_empty() {
            return Self::default();
        }
        let uploads: Vec<u64> = samples.iter().map(|s| s.upload_us).collect();
        let decode: Vec<u64> = samples.iter().map(|s| s.decode_us).collect();
        let acquire: Vec<u64> = samples.iter().map(|s| s.acquire_us).collect();
        let submit: Vec<u64> = samples.iter().map(|s| s.submit_us).collect();
        let total: Vec<u64> = samples.iter().map(|s| s.total_us).collect();
        let retire: Vec<u64> = samples.iter().map(|s| s.retire_us).collect();
        let record: Vec<u64> = samples.iter().map(|s| s.record_us).collect();
        let total_uploads: u64 = samples.iter().map(|s| u64::from(s.uploads)).sum();
        Self {
            frames: samples.len(),
            total_uploads,
            upload_us: QuantilesUs::from_samples(&uploads),
            decode_us: QuantilesUs::from_samples(&decode),
            acquire_us: QuantilesUs::from_samples(&acquire),
            submit_us: QuantilesUs::from_samples(&submit),
            total_us: QuantilesUs::from_samples(&total),
            retire_us: QuantilesUs::from_samples(&retire),
            record_us: QuantilesUs::from_samples(&record),
        }
    }
}

pub struct StageProfiler {
    pending_uploads: u32,
    pending_upload_us: u64,
    frames_seen: u64,
    buffered_count: usize,
    buffer: String,
    emit_stderr: bool,
    #[cfg(test)]
    recorded: Vec<StageSample>,
}

impl StageProfiler {
    pub fn from_env() -> Option<Self> {
        (std::env::var_os("IOSWINE_METAL_PROFILE").as_deref() == Some("1".as_ref())).then(Self::new)
    }

    pub fn new() -> Self {
        Self {
            pending_uploads: 0,
            pending_upload_us: 0,
            frames_seen: 0,
            buffered_count: 0,
            buffer: String::with_capacity(FLUSH_WINDOW * 144),
            emit_stderr: true,
            #[cfg(test)]
            recorded: Vec::new(),
        }
    }

    #[cfg(test)]
    pub fn new_silent() -> Self {
        let mut p = Self::new();
        p.emit_stderr = false;
        p
    }

    pub fn record_upload(&mut self, elapsed_us: u64) {
        self.record_upload_batch(1, elapsed_us);
    }

    pub fn record_upload_batch(&mut self, count: u32, elapsed_us: u64) {
        self.pending_uploads = self.pending_uploads.saturating_add(count);
        self.pending_upload_us = self.pending_upload_us.saturating_add(elapsed_us);
    }

    pub fn commit_frame(
        &mut self,
        serial: u64,
        decode_us: u64,
        timing: SubmitTiming,
        total_us: u64,
        backdrop: BackdropDeltas,
    ) -> StageSample {
        self.frames_seen = self.frames_seen.wrapping_add(1);
        let frame = if serial != 0 { serial } else { self.frames_seen };
        let sample = StageSample {
            frame,
            uploads: std::mem::take(&mut self.pending_uploads),
            upload_us: std::mem::take(&mut self.pending_upload_us),
            decode_us,
            acquire_us: timing.acquire_us,
            submit_us: timing.submit_us,
            retire_us: timing.retire_us,
            record_us: timing.record_us,
            total_us,
            bd_hit: backdrop.hits,
            bd_miss: backdrop.misses,
            bd_fb: backdrop.fallbacks,
        };
        let _ = writeln!(self.buffer, "{sample}");
        self.buffered_count += 1;
        #[cfg(test)]
        self.recorded.push(sample);
        if self.buffered_count >= FLUSH_WINDOW {
            self.flush();
        }
        sample
    }

    pub fn flush(&mut self) {
        if self.buffer.is_empty() {
            return;
        }
        if self.emit_stderr {
            let _ = std::io::stderr()
                .lock()
                .write_all(self.buffer.as_bytes());
        }
        self.buffer.clear();
        self.buffered_count = 0;
    }

    #[cfg(test)]
    pub fn samples(&self) -> &[StageSample] {
        &self.recorded
    }

    #[cfg(test)]
    pub fn buffered_text(&self) -> &str {
        &self.buffer
    }
}

impl Drop for StageProfiler {
    fn drop(&mut self) {
        self.flush();
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn scanout_breakdown_excludes_gpu_fence_waits_from_presenter_retire() {
        use std::time::{Duration, Instant};
        let start = Instant::now();
        let marks = [0, 100, 3100, 3500, 4300].map(|us| start + Duration::from_micros(us));
        let timing = SubmitTiming::scanout(marks, true);
        assert_eq!(
            (timing.acquire_us, timing.retire_us, timing.record_us),
            (3500, 3000, 800)
        );
        assert_eq!(SubmitTiming::scanout(marks, false).retire_us, 0);
    }

    #[test]
    fn accumulates_uploads_and_resets_per_frame() {
        let mut prof = StageProfiler::new_silent();
        prof.record_upload(120);
        prof.record_upload(280);
        let timing = SubmitTiming {
            acquire_us: 310,
            submit_us: 820,
            retire_us: 280,
            record_us: 820,
        };
        let s1 = prof.commit_frame(
            10,
            45,
            timing,
            1250,
            BackdropDeltas {
                hits: 2,
                misses: 1,
                fallbacks: 0,
            },
        );
        assert_eq!(
            s1,
            StageSample {
                frame: 10,
                uploads: 2,
                upload_us: 400,
                decode_us: 45,
                acquire_us: 310,
                submit_us: 820,
                total_us: 1250,
                retire_us: 280,
                record_us: 820,
                bd_hit: 2,
                bd_miss: 1,
                bd_fb: 0,
            }
        );
        assert_eq!(
            s1.to_string(),
            "[iwm-prof] frame=10 uploads=2 upload_us=400 decode_us=45 acquire_us=310 submit_us=820 total_us=1250 retire_us=280 record_us=820 bd_hit=2 bd_miss=1 bd_fb=0"
        );
        // Next frame without uploads or backdrops sees zeroed counters.
        let readback = SubmitTiming { submit_us: 500, ..Default::default() };
        let s2 = prof.commit_frame(0, 30, readback, 560, BackdropDeltas::default());
        assert_eq!(s2.frame, 2);
        assert_eq!(s2.uploads, 0);
        assert_eq!(s2.upload_us, 0);
        assert_eq!((s2.retire_us, s2.record_us), (0, 0));
        assert_eq!((s2.bd_hit, s2.bd_miss, s2.bd_fb), (0, 0, 0));
        assert!(prof.buffered_text().contains(&s1.to_string()));
        assert!(prof.buffered_text().contains(&s2.to_string()));
    }

    #[test]
    fn flushes_at_window_boundary() {
        let mut prof = StageProfiler::new_silent();
        for i in 1..=(FLUSH_WINDOW as u64) {
            prof.commit_frame(
                i,
                10,
                SubmitTiming::default(),
                70,
                BackdropDeltas::default(),
            );
        }
        assert!(
            prof.buffered_text().is_empty(),
            "buffer should flush at FLUSH_WINDOW={FLUSH_WINDOW}"
        );
        assert_eq!(prof.samples().len(), FLUSH_WINDOW);
    }

    #[test]
    fn stage_summary_quantiles_match_expected() {
        assert_eq!(StageSummary::compute(&[]).frames, 0);
        let mut samples = Vec::new();
        for i in 1..=20u64 {
            samples.push(StageSample {
                frame: i,
                uploads: (i % 3) as u32,
                upload_us: i * 100,
                decode_us: i * 10,
                acquire_us: i * 50,
                submit_us: i * 200,
                total_us: i * 300,
                retire_us: i * 40,
                record_us: i * 200,
                bd_hit: 0,
                bd_miss: 0,
                bd_fb: 0,
            });
        }
        let summary = StageSummary::compute(&samples);
        assert_eq!(summary.frames, 20);
        assert_eq!(summary.upload_us.max, 2000);
        assert_eq!(summary.decode_us.p50, 110);
        assert_eq!(summary.submit_us.p95, 3800);
        assert_eq!(summary.retire_us.p95, 760);
        assert_eq!(summary.record_us.p95, 3800);
        assert_eq!(summary.total_us.mean, 3150);
        assert_eq!(summary.acquire_us.count, 20);
    }
}
