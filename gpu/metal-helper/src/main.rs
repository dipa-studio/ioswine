mod cache;
mod compute087;
mod driver;
mod gpu;
mod gpu_pool;
mod metallib;
#[cfg(target_os = "android")]
#[path = "../../m2v-probe/src/hal.rs"]
mod hal;
#[cfg(all(test, target_os = "linux"))]
#[path = "gpu/scanout/presenter.rs"]
mod presenter_wire_tests;
#[cfg(all(test, target_os = "linux"))]
#[path = "gpu/scanout/profile.rs"]
mod scanout_profile_tests;
#[cfg(all(test, target_os = "linux"))]
#[path = "gpu/scanout/timeline.rs"]
mod timeline;
#[cfg(any(target_os = "android", test))]
mod scene_identity;
#[cfg(all(feature = "yattee-scroll", any(target_os = "android", test)))]
mod scroll_revision;
mod shaders;
mod stage_profile;
mod wire087;
#[cfg(test)]
mod tests087 {
    include!("tests087.rs");
    mod vertex_input {
        use super::*;
        include!("render087.rs");
    }
}
use ash::vk;
use gpu::{Gpu, Pipeline, Resource};
use shaders::{Lib, Program};
use std::{
    collections::HashMap,
    error::Error,
    io::{self, Read, Write},
    os::unix::{
        fs::PermissionsExt,
        net::{UnixListener, UnixStream},
    },
    path::PathBuf,
    rc::Rc,
    sync::{
        atomic::{AtomicUsize, Ordering},
        Arc,
    },
};
type Result<T> = std::result::Result<T, Box<dyn Error>>;
const MAGIC: u32 = 0x314d5749;
const MAGIC2: u32 = 0x324d5749;
// Dedicated CA clients request a disposition word on op20. Untagged Metal
// clients retain their original config and empty scene replies.
const CA_CONFIG_RECEIPTS: u32 = 1 << 31;
// With receipts, a client that saw `scanout-timing-v1` in HELLO may also ask
// for the presenter timeline: op20 then answers 24 bytes, the disposition
// word, frames the presenter still holds | its credits << 16, the latest IWC1
// latch and the latch cadence (CLOCK_MONOTONIC ns, 0 = unknown), so the guest paces captures to
// the real display and does not submit into a full presenter queue.
const CA_CONFIG_TIMING: u32 = 1 << 30;
#[cfg(any(target_os = "android", all(test, target_os = "linux")))]
const CA_REVOKED: u32 = 2;

#[cfg(any(test, target_os = "android"))]
fn peer_revoked(error: &(dyn Error + 'static)) -> bool {
    error.downcast_ref::<io::Error>().is_some_and(|e| {
        matches!(
            e.kind(),
            io::ErrorKind::BrokenPipe
                | io::ErrorKind::ConnectionReset
                | io::ErrorKind::UnexpectedEof
        )
    })
}
const OP_UPLOAD_BATCH: u32 = 23;
const MAX_BATCH: usize = 64;
const TEXTURE_BUDGET: usize = 256 << 20;
const MAX: usize = 64 << 20;

enum Reply {
    Empty,
    Word([u8; 4]),
    Bytes(Vec<u8>),
}
impl Reply {
    fn word(value: u32) -> Self {
        Self::Word(value.to_le_bytes())
    }
    fn bytes(&self) -> &[u8] {
        match self {
            Self::Empty => &[],
            Self::Word(word) => word,
            Self::Bytes(bytes) => bytes,
        }
    }
}

#[cfg(any(target_os = "android", test))]
enum FrameError {
    Rejected(Box<dyn Error>),
    Broken(Box<dyn Error>),
}
#[cfg(any(target_os = "android", test))]
impl FrameError {
    fn recording(error: Box<dyn Error>) -> Self {
        if error.is::<vk::Result>()
            || matches!(
                error.downcast_ref(),
                Some(ioswine_backdrop::Error::Vulkan(_))
            )
        {
            Self::Broken(error)
        } else {
            Self::Rejected(error)
        }
    }
}
#[cfg(any(target_os = "android", test))]
impl From<Box<dyn Error>> for FrameError {
    fn from(error: Box<dyn Error>) -> Self {
        Self::Broken(error)
    }
}

#[cfg(any(target_os = "android", test))]
fn scanout_frame<T, R>(
    generation: &mut Option<T>,
    render: impl FnOnce(&mut T) -> std::result::Result<R, FrameError>,
) -> Result<R> {
    match render(generation.as_mut().ok_or("scanout not negotiated")?) {
        Ok(result) => Ok(result),
        Err(FrameError::Rejected(e)) => Err(e),
        Err(FrameError::Broken(e)) => {
            generation.take();
            Err(e)
        }
    }
}
#[derive(Clone, Copy, PartialEq, Eq, Hash, Debug)]
enum Stage {
    Vertex = 1,
    Fragment = 2,
}
impl Stage {
    fn flags(self) -> vk::ShaderStageFlags {
        match self {
            Self::Vertex => vk::ShaderStageFlags::VERTEX,
            Self::Fragment => vk::ShaderStageFlags::FRAGMENT,
        }
    }
}
#[derive(PartialEq, Eq, Hash)]
struct Slot(Stage, u32);
struct Cursor<'a>(&'a [u8]);
impl<'a> Cursor<'a> {
    fn words<const N: usize>(&mut self) -> Result<[u32; N]> {
        let mut words = [0; N];
        for w in &mut words {
            *w = self.u()?;
        }
        Ok(words)
    }
    fn take(&mut self, n: usize) -> Result<&'a [u8]> {
        let (a, b) = self.0.split_at_checked(n).ok_or("truncated packet")?;
        self.0 = b;
        Ok(a)
    }
    fn u(&mut self) -> Result<u32> {
        Ok(u32::from_le_bytes(self.take(4)?.try_into()?))
    }
    fn floats<const N: usize>(&mut self) -> Result<[f32; N]> {
        let mut a = [0.; N];
        for v in &mut a {
            *v = f32::from_bits(self.u()?);
        }
        Ok(a)
    }
    fn done(&self) -> Result<()> {
        if self.0.is_empty() {
            Ok(())
        } else {
            Err("unexpected trailing data".into())
        }
    }
}
struct Draw<'a> {
    extended: Option<wire087::DrawState<'a>>,
    pso: u32,
    primitive: u32,
    start: u32,
    count: u32,
    scissor: [u32; 4],
    viewport: [f32; 6],
    bindings: HashMap<Slot, &'a [u8]>,
    textures: HashMap<u32, u32>,
    samplers: HashMap<u32, u32>,
    blend_color: [f32; 4],
}
struct Pass<'a> {
    w: u32,
    h: u32,
    load: u32,
    store: bool,
    clear: [f32; 4],
    input: &'a [u8],
    draws: Vec<Draw<'a>>,
}
impl<'a> Pass<'a> {
    #[cfg(any(target_os = "android", test))]
    fn validate_scanout(&self, width: u32, height: u32) -> Result<()> {
        if (self.w, self.h) != (width, height) || self.load != 2 || !self.store {
            return Err("scanout requires full clear/store of the negotiated extent".into());
        }
        Ok(())
    }
    fn parse(mut c: Cursor<'a>, extended: bool) -> Result<Self> {
        let (w, h, load, store) = (c.u()?, c.u()?, c.u()?, c.u()?);
        let clear = c.floats()?;
        if w == 0
            || h == 0
            || w > 16384
            || h > 16384
            || w as u64 * h as u64 * 4 > MAX as u64
            || load > 2
            || store > 1
        {
            return Err("invalid color attachment".into());
        }
        let input = c.take(if load == 1 {
            w as usize * h as usize * 4
        } else {
            0
        })?;
        let mut draws = vec![];
        while !c.0.is_empty() {
            let (pso, primitive, start, count) = (c.u()?, c.u()?, c.u()?, c.u()?);
            let scissor = [c.u()?, c.u()?, c.u()?, c.u()?];
            let viewport = c.floats()?;
            let nb = c.u()?;
            let [x, y, sw, sh] = scissor;
            let [_, _, vw, vh, near, far] = viewport;
            if !(1..=4).contains(&primitive)
                || count > 16 << 20
                || start.checked_add(count).is_none()
                || x > w
                || sw > w - x
                || y > h
                || sh > h - y
                || !viewport.iter().all(|v| v.is_finite())
                || vw <= 0.
                || vh <= 0.
                || !(0.0..=1.0).contains(&near)
                || !(0.0..=1.0).contains(&far)
                || nb > if extended { 62 + 128 + 16 + 1 } else { 62 }
                || draws.len() >= 1024
            {
                return Err("invalid draw parameters".into());
            }
            let mut bindings = HashMap::new();
            let mut textures = HashMap::new();
            let mut samplers = HashMap::new();
            let mut blend_color = None;
            for _ in 0..nb {
                let (kind, slot, n) = (c.u()?, c.u()?, c.u()? as usize);
                if extended && matches!(kind, 3 | 4) {
                    let (map, limit) = if kind == 3 {
                        (&mut textures, 128)
                    } else {
                        (&mut samplers, 16)
                    };
                    if slot >= limit || n != 4 || map.insert(slot, c.u()?).is_some() {
                        return Err("invalid or duplicate sampled resource binding".into());
                    }
                    continue;
                }
                if extended && kind == 5 {
                    if slot != 0 || n != 16 || blend_color.replace(c.floats()?).is_some() {
                        return Err("invalid blend constants".into());
                    }
                    continue;
                }
                let stage = match kind {
                    1 => Stage::Vertex,
                    2 => Stage::Fragment,
                    _ => return Err("unknown binding stage".into()),
                };
                if slot >= 31 || n == 0 || bindings.insert(Slot(stage, slot), c.take(n)?).is_some()
                {
                    return Err("invalid or duplicate buffer binding".into());
                }
            }
            draws.push(Draw {
                extended: None,
                pso,
                primitive,
                start,
                count,
                scissor,
                viewport,
                bindings,
                textures,
                samplers,
                blend_color: blend_color.unwrap_or([0.; 4]),
            });
        }
        Ok(Self {
            w,
            h,
            load,
            store: store != 0,
            clear,
            input,
            draws,
        })
    }
}
#[cfg(any(target_os = "android", test))]
#[derive(Clone, Copy, Debug, Default)]
struct IdleMaintenance {
    next_gpu_poll: Option<std::time::Instant>,
    gpu_poll_step: u8,
    pipeline_flush_at: Option<std::time::Instant>,
    pipeline_retry_step: u8,
}

#[cfg(any(target_os = "android", test))]
impl IdleMaintenance {
    const GPU_POLL_MS: [u64; 5] = [8, 8, 16, 32, 64];
    const PIPELINE_QUIET_MS: [u64; 4] = [500, 500, 1000, 2000];

    fn gpu_poll_delay(step: u8) -> std::time::Duration {
        let idx = usize::from(step).min(Self::GPU_POLL_MS.len() - 1);
        std::time::Duration::from_millis(Self::GPU_POLL_MS[idx])
    }

    fn pipeline_delay(step: u8) -> std::time::Duration {
        let idx = usize::from(step).min(Self::PIPELINE_QUIET_MS.len() - 1);
        std::time::Duration::from_millis(Self::PIPELINE_QUIET_MS[idx])
    }

    fn note_activity(&mut self) {
        self.next_gpu_poll = None;
        self.gpu_poll_step = 0;
        self.pipeline_flush_at = None;
        self.pipeline_retry_step = 0;
    }

    fn plan_deadline(
        &mut self,
        now: std::time::Instant,
        has_in_flight_gpu: bool,
        pipeline_dirty: bool,
    ) -> Option<std::time::Instant> {
        if has_in_flight_gpu {
            self.pipeline_flush_at = None;
            let poll_at = *self
                .next_gpu_poll
                .get_or_insert_with(|| now + Self::gpu_poll_delay(self.gpu_poll_step));
            return Some(poll_at);
        }
        self.next_gpu_poll = None;
        self.gpu_poll_step = 0;
        if pipeline_dirty {
            let flush_at = *self
                .pipeline_flush_at
                .get_or_insert_with(|| now + Self::pipeline_delay(self.pipeline_retry_step));
            return Some(flush_at);
        }
        self.pipeline_flush_at = None;
        self.pipeline_retry_step = 0;
        None
    }

    fn on_idle_tick(
        &mut self,
        now: std::time::Instant,
        mut poll_gpu: impl FnMut() -> Result<bool>,
        mut try_flush_pipeline: impl FnMut() -> bool,
        pipeline_dirty: bool,
    ) -> Result<()> {
        if self.next_gpu_poll.is_some_and(|t| now >= t) {
            self.next_gpu_poll = None;
            if poll_gpu()? {
                self.gpu_poll_step = self.gpu_poll_step.saturating_add(1);
                self.next_gpu_poll = Some(now + Self::gpu_poll_delay(self.gpu_poll_step));
            } else {
                self.gpu_poll_step = 0;
            }
            return Ok(());
        }
        if self.pipeline_flush_at.is_some_and(|t| now >= t) {
            self.pipeline_flush_at = None;
            if pipeline_dirty {
                if try_flush_pipeline() {
                    self.pipeline_retry_step = 0;
                } else {
                    self.pipeline_retry_step = self.pipeline_retry_step.saturating_add(1);
                    self.pipeline_flush_at =
                        Some(now + Self::pipeline_delay(self.pipeline_retry_step));
                }
            } else {
                self.pipeline_retry_step = 0;
            }
        }
        Ok(())
    }
}

#[cfg(any(target_os = "android", all(test, target_os = "linux")))]
fn wait_stream_until(stream: &UnixStream, deadline: std::time::Instant) -> Result<bool> {
    use std::os::fd::AsRawFd;
    loop {
        let remaining = deadline.saturating_duration_since(std::time::Instant::now());
        let timeout = if remaining.is_zero() {
            0
        } else {
            let ms = remaining.as_millis();
            let rounded = if remaining.subsec_nanos() % 1_000_000 != 0 {
                ms.saturating_add(1)
            } else {
                ms
            };
            rounded.min(libc::c_int::MAX as u128) as libc::c_int
        };
        let mut p = libc::pollfd {
            fd: stream.as_raw_fd(),
            events: libc::POLLIN,
            revents: 0,
        };
        let rc = unsafe { libc::poll(&mut p, 1, timeout) };
        if rc < 0 {
            let err = io::Error::last_os_error();
            if err.kind() == io::ErrorKind::Interrupted {
                continue;
            }
            return Err(err.into());
        }
        if rc == 0 {
            if std::time::Instant::now() < deadline {
                continue;
            }
            return Ok(false);
        }
        return Ok(true);
    }
}

#[cfg(target_os = "android")]
fn reclaim_retired_up_to(
    gpu: &Gpu,
    scene: &mut Option<gpu::scene::Scene>,
    retired: &mut Vec<(u32, u64, Resource)>,
    texture_bytes: &mut usize,
    completed: u64,
) -> Result<()> {
    let mut i = 0;
    while i < retired.len() {
        if retired[i].1 <= completed {
            let (id, _, res) = retired.swap_remove(i);
            if let Some(scene) = scene.as_mut() {
                scene.release(id)?;
            }
            gpu.cancel_upload(&res);
            *texture_bytes -= res.bytes;
        } else {
            i += 1;
        }
    }
    Ok(())
}

struct Session {
    // All Vulkan-owning handles must drop before `gpu` (Rust field order).
    #[cfg(target_os = "android")]
    scanout: Option<gpu::scanout::Output>,
    #[cfg(all(test, target_os = "linux"))]
    scanout: Option<presenter_wire_tests::Peer>,
    #[cfg(any(target_os = "android", all(test, target_os = "linux")))]
    ca_receipts: bool,
    #[cfg(any(target_os = "android", all(test, target_os = "linux")))]
    ca_timing: bool,
    #[cfg(any(target_os = "android", all(test, target_os = "linux")))]
    idle: IdleMaintenance,
    #[cfg(target_os = "android")]
    snapshots: HashMap<u32, gpu::scanout::Snapshot>,
    #[cfg(target_os = "android")]
    guest_pid: u32,
    #[cfg(all(feature = "yattee-scroll", target_os = "android"))]
    scroll_socket: PathBuf,
    #[cfg(all(feature = "yattee-scroll", target_os = "android"))]
    scroll_tag: Option<[u8; 16]>,
    scene: Option<gpu::scene::Scene>,
    paint_scratch: Vec<ioswine_backdrop::scene::Paint>,
    libs: HashMap<u32, (cache::Key, Lib)>,
    psos: HashMap<u32, Rc<Pipeline>>,
    kernels: HashMap<u32, gpu::compute::Kernel>,
    resources: HashMap<u32, Resource>,
    texture_bytes: usize,
    #[cfg(target_os = "android")]
    retired: Vec<(u32, u64, Resource)>,
    matrices: HashMap<u32, [f32; 20]>,
    materials: HashMap<u32, ioswine_backdrop::BackdropMaterial>,
    stage_profiler: Option<stage_profile::StageProfiler>,
    gpu: Gpu,
    next: u32,
}
impl Session {
    /// op20 disposition for CA receipt clients, with the presenter timeline
    /// when the client negotiated CA_CONFIG_TIMING.
    #[cfg(any(target_os = "android", all(test, target_os = "linux")))]
    fn scene_reply(&self, disposition: u32) -> Reply {
        if !self.ca_timing {
            return Reply::word(disposition);
        }
        let (held, latch, period) = self.scanout.as_ref().map_or((0, 0, 0), |s| s.display_timing());
        let mut b = Vec::with_capacity(24);
        b.extend(disposition.to_le_bytes());
        b.extend(held.to_le_bytes());
        b.extend(latch.to_le_bytes());
        b.extend(period.to_le_bytes());
        Reply::Bytes(b)
    }
    /// Drop every per-session object (declaration order: scanout, scene,
    /// resources...) and keep only the device for the next session.
    fn into_gpu(self) -> Gpu {
        let Session { gpu, .. } = self;
        gpu
    }
    #[cfg(any(target_os = "android", all(test, target_os = "linux")))]
    fn discard_revoked_scanout(&mut self) -> Result<()> {
        // The dead presenter cannot acknowledge another frame. Fence our own
        // GPU work before releasing its slots; the session owns the textures.
        #[cfg(target_os = "android")]
        if let Some(out) = &mut self.scanout {
            out.wait_all_gpu()?;
        }
        self.scanout.take();
        Ok(())
    }

    #[cfg(any(target_os = "android", all(test, target_os = "linux")))]
    fn run_idle_maintenance(&mut self, now: std::time::Instant) -> Result<()> {
        let pipeline_dirty = self.gpu.pipeline_cache_dirty();
        let gpu = &self.gpu;
        #[cfg(target_os = "android")]
        let (scanout, retired, scene, texture_bytes) = (
            &mut self.scanout,
            &mut self.retired,
            &mut self.scene,
            &mut self.texture_bytes,
        );
        self.idle.on_idle_tick(
            now,
            || {
                #[cfg(target_os = "android")]
                {
                    if let Some(out) = scanout.as_mut() {
                        let completed = out.poll_completed_gpu()?;
                        reclaim_retired_up_to(gpu, scene, retired, texture_bytes, completed)?;
                        Ok(out.has_in_flight_gpu())
                    } else {
                        reclaim_retired_up_to(gpu, scene, retired, texture_bytes, u64::MAX)?;
                        Ok(false)
                    }
                }
                #[cfg(not(target_os = "android"))]
                {
                    Ok(false)
                }
            },
            || gpu.try_flush_pipeline_cache(),
            pipeline_dirty,
        )
    }

    #[cfg(any(target_os = "android", all(test, target_os = "linux")))]
    fn wait_for_request(&mut self, stream: &UnixStream) -> Result<bool> {
        let now = std::time::Instant::now();
        #[cfg(target_os = "android")]
        let in_flight = self.scanout.as_ref().is_some_and(|o| o.has_in_flight_gpu());
        #[cfg(all(test, target_os = "linux"))]
        let in_flight = false;
        let pipeline_dirty = self.gpu.pipeline_cache_dirty();
        let deadline = self.idle.plan_deadline(now, in_flight, pipeline_dirty);

        let ready = if let Some(out) = &mut self.scanout {
            out.wait_for_guest_until(stream, deadline)
        } else if let Some(deadline) = deadline {
            wait_stream_until(stream, deadline)
        } else {
            return Ok(true);
        };
        match ready {
            Err(e) if peer_revoked(e.as_ref()) => {
                self.discard_revoked_scanout()?;
                self.idle.note_activity();
                Ok(true)
            }
            Ok(false) => {
                self.run_idle_maintenance(std::time::Instant::now())?;
                Ok(false)
            }
            Ok(true) => {
                self.idle.note_activity();
                Ok(true)
            }
            Err(e) => Err(e),
        }
    }

    #[cfg(target_os = "android")]
    fn drain_scanout(&mut self) -> Result<()> {
        if let Some(mut out) = self.scanout.take() {
            // finish waits all GPU fences before it reads outstanding IWC1
            // completions. A vanished peer owns no reusable slot in this output.
            match out.finish() {
                Err(e) if peer_revoked(e.as_ref()) => (),
                result => result?,
            }
        }
        self.reclaim_textures(true)
    }
    // Deferred texture reclamation keyed by the scalar GPU completion watermark:
    // when `wait` is false, poll fences without stalling and reclaim only textures
    // retired at or before `completed_gpu_frame`. When `wait` is true (budget
    // pressure, explicit op=8 sync, or drain), wait all GPU fences first.
    #[cfg(target_os = "android")]
    fn reclaim_textures(&mut self, wait: bool) -> Result<()> {
        if self.retired.is_empty() {
            return Ok(());
        }
        let completed = if let Some(out) = &mut self.scanout {
            if wait {
                out.wait_all_gpu()?;
                out.completed_gpu_frame()
            } else {
                out.poll_completed_gpu()?
            }
        } else {
            u64::MAX
        };
        reclaim_retired_up_to(
            &self.gpu,
            &mut self.scene,
            &mut self.retired,
            &mut self.texture_bytes,
            completed,
        )
    }
    #[cfg(test)]
    fn dispatch(&mut self, op: u32, body: &[u8]) -> Result<Vec<u8>> {
        Ok(match self.dispatch_reply(op, body)? {
            Reply::Empty => Vec::new(),
            Reply::Word(word) => word.to_vec(),
            Reply::Bytes(bytes) => bytes,
        })
    }
    fn dispatch_reply(&mut self, op: u32, body: &[u8]) -> Result<Reply> {
        #[cfg(all(feature = "yattee-scroll", any(target_os = "android", test)))]
        let (op, body, scroll_tag) = {
            #[cfg(target_os = "android")]
            let authorized = |tag: &[u8; 16]| {
                self.scanout
                    .as_ref()
                    .is_some_and(|o| o.scroll.as_ref().is_some_and(|s| s.authorizes(tag)))
            };
            #[cfg(not(target_os = "android"))]
            let authorized = |_: &[u8; 16]| false;
            match scroll_revision::unwrap_tagged_scene(op, body, authorized)? {
                Some((tag, scene)) => (20, scene, Some(tag)),
                None => (op, body, None),
            }
        };
        #[cfg(all(feature = "yattee-scroll", not(target_os = "android"), test))]
        let _ = scroll_tag;
        let mut c = Cursor(body);
        match op {
            0x8700..=0x870a | 0x870d | 0x870e => self.dispatch087(op, c),
            0x870b | 0x870c => self.compute087(op, c),
            #[cfg(all(feature = "yattee-scroll", any(target_os = "android", test)))]
            scroll_revision::IW_SCROLL_SESSION => {
                #[cfg(target_os = "android")]
                {
                    self.scroll_tag = Some(scroll_revision::parse_session_tag(
                        body,
                        self.scroll_tag.is_some(),
                        self.scanout.is_some(),
                        self.next,
                    )?);
                }
                #[cfg(not(target_os = "android"))]
                {
                    let _ = scroll_revision::parse_session_tag(body, false, false, self.next)?;
                }
                Ok(Reply::Empty)
            }
            2 | 3 => {
                let id = self.id()?;
                let key = cache::key(&[&op.to_le_bytes(), body]);
                let lib = if op == 2 {
                    Lib::source_cached(body, &self.gpu.cache, &key)?
                } else {
                    Lib::Air(metal2vulkan::library::Library::from_metallib(
                        &metallib::with_extended_header(body),
                    )?)
                };
                self.libs.insert(id, (key, lib));
                eprintln!(
                    "library={id} frontend={}",
                    if op == 2 { "mslc" } else { "metal2vulkan AIR" }
                );
                Ok(Reply::word(id))
            }
            4 => {
                let lib = self.libs.get(&c.u()?).ok_or("unknown library")?;
                Ok(Reply::word(lib.1.ty(std::str::from_utf8(c.0)?)?))
            }
            5 | 9 => {
                use metal2vulkan::{metal::PixelFormat, pipeline::ColorAttachmentDescriptor};
                let id = self.id()?;
                let mut color = ColorAttachmentDescriptor::new(PixelFormat::BGRA8Unorm);
                let params = if op == 9 {
                    let params = c.take(32)?;
                    wire087::blend(&mut color, &mut Cursor(params))?;
                    params
                } else {
                    &[]
                };
                if c.u()? != 80 {
                    return Err("only BGRA8Unorm supported".into());
                }
                let (vk, v) = self.libs.get(&c.u()?).ok_or("unknown vertex library")?;
                let (fk, f) = self.libs.get(&c.u()?).ok_or("unknown fragment library")?;
                let n = c.u()?;
                let vn = std::str::from_utf8(c.take(n as usize)?)?;
                let fnm = std::str::from_utf8(c.0)?;
                let key = cache::key(&[vk, fk, vn.as_bytes(), fnm.as_bytes(), params]);
                let p = if let Some(p) = self.psos.values().find(|p| p.key == key) {
                    p.clone()
                } else {
                    let colors = wire087::single(color);
                    let program =
                        Program::compile(&self.gpu, v, vn, f, fnm, &colors, [80, 0, 0, 1], &key)?;
                    Rc::new(self.gpu.pipeline(program, colors, key, None)?)
                };
                self.psos.insert(id, p);
                eprintln!("pipeline={id} vertex={vn} fragment={fnm}");
                Ok(Reply::word(id))
            }
            6 | 12 => self
                .gpu
                .render(&Pass::parse(c, op == 12)?, &self.psos, &self.resources)
                .map(Reply::Bytes),
            OP_UPLOAD_BATCH => self.upload_batch(c),
            10 | 11 => {
                let id = self.id()?;
                let resource = if op == 10 {
                    let upload_start = self
                        .stage_profiler
                        .as_ref()
                        .map(|_| std::time::Instant::now());
                    #[cfg(target_os = "android")]
                    if body.len() + self.texture_bytes > TEXTURE_BUDGET {
                        self.reclaim_textures(false)?;
                        if body.len() + self.texture_bytes > TEXTURE_BUDGET {
                            self.reclaim_textures(true)?;
                        }
                    }
                    if body.len() + self.texture_bytes > TEXTURE_BUDGET {
                        return Err("session texture memory limit".into());
                    }
                    let (format, w, h) = (c.u()?, c.u()?, c.u()?);
                    let image = self.gpu.texture(format, w, h, c.0)?;
                    #[cfg(all(feature = "yattee-scroll", target_os = "android"))]
                    if let Some(s) = self.scanout.as_mut().and_then(|o| o.scroll.as_mut()) {
                        s.upload(id, w, h, c.0);
                    }
                    if let (Some(prof), Some(t0)) = (&mut self.stage_profiler, upload_start) {
                        prof.record_upload(t0.elapsed().as_micros() as u64);
                    }
                    image
                } else {
                    let (min, mag, s, t) = (c.u()?, c.u()?, c.u()?, c.u()?);
                    c.done()?;
                    self.gpu.sampler(min, mag, s, t)?
                };
                self.texture_bytes += resource.bytes;
                self.resources.insert(id, resource);
                Ok(Reply::word(id))
            }
            7 => {
                let id = c.u()?;
                c.done()?;
                #[cfg(all(feature = "yattee-scroll", target_os = "android"))]
                if let Some(s) = self.scanout.as_mut().and_then(|o| o.scroll.as_mut()) {
                    s.release(id);
                }
                if let Some(resource) = self.resources.get(&id) {
                    #[cfg(target_os = "android")]
                    if let Some(out) = &self.scanout {
                        if out.has_in_flight_gpu() {
                            let retire_after = out.last_submitted_frame();
                            self.retired.push((
                                id,
                                retire_after,
                                self.resources.remove(&id).unwrap(),
                            ));
                            return Ok(Reply::Empty);
                        }
                    }
                    if let Some(scene) = &mut self.scene {
                        scene.release(id)?;
                    }
                    self.gpu.cancel_upload(resource);
                    self.texture_bytes -= self.resources.remove(&id).unwrap().bytes;
                    return Ok(Reply::Empty);
                }
                #[cfg(target_os = "android")]
                if self.snapshots.remove(&id).is_some() {
                    return Ok(Reply::Empty);
                }
                if self.libs.remove(&id).is_none() && self.psos.remove(&id).is_none() && self.kernels.remove(&id).is_none() {
                    return Err("unknown release handle".into());
                }
                Ok(Reply::Empty)
            }
            8 => {
                c.done()?;
                #[cfg(target_os = "android")]
                if let Some(out) = &mut self.scanout {
                    out.wait_all_gpu()?;
                }
                #[cfg(target_os = "android")]
                self.reclaim_textures(true)?;
                self.gpu.sync_uploads()?;
                // Android persists dirty pipeline data from idle maintenance with a
                // nonblocking lock; keep disk I/O off the commit caller's path.
                #[cfg(not(target_os = "android"))]
                self.gpu.flush_pipeline_cache();
                Ok(Reply::Empty)
            }
            13 => {
                c.done()?;
                #[cfg(target_os = "android")]
                if self.scanout.is_some() {
                    return Ok(Reply::word(5));
                }
                Ok(Reply::word(1))
            }
            14 => {
                let (width, h, format) = (c.u()?, c.u()?, c.u()?);
                c.done()?;
                let timing = width & CA_CONFIG_RECEIPTS != 0 && width & CA_CONFIG_TIMING != 0;
                let w = width & !(CA_CONFIG_RECEIPTS | if timing { CA_CONFIG_TIMING } else { 0 });
                let detach = width & !CA_CONFIG_TIMING == CA_CONFIG_RECEIPTS && h == 0;
                if format != 80 || (!detach && (!(1..=4096).contains(&w) || !(1..=4096).contains(&h))) {
                    return Err("invalid BGRA drawable dimensions/format".into());
                }
                #[cfg(target_os = "android")]
                {
                    self.ca_receipts = width & CA_CONFIG_RECEIPTS != 0;
                    self.ca_timing = timing;
                    if self.ca_receipts {
                        self.drain_scanout()?;
                        if detach { return Ok(Reply::word(5)); }
                    }
                }
                #[cfg(target_os = "android")]
                if self.gpu.scanout.is_some() {
                    if !self
                        .scanout
                        .as_ref()
                        .is_some_and(|s| s.matches(self.guest_pid, w, h))
                    {
                        if let Some(mut previous) = self.scanout.take() {
                            previous.finish()?;
                        }
                        match gpu::scanout::Output::new(&self.gpu, self.guest_pid, w, h) {
                            Ok(output) => {
                                self.scanout = Some(output);
                                #[cfg(feature = "yattee-scroll")]
                                if let Some(tag) = &self.scroll_tag {
                                    self.scanout.as_mut().unwrap().arm_scroll(
                                        &self.gpu,
                                        &self.scroll_socket,
                                        tag,
                                    );
                                }
                            }
                            Err(e) => {
                                eprintln!("IWC1 unavailable: {e}");
                                return Ok(Reply::word(1));
                            }
                        }
                    }
                    if self.ca_receipts && !detach && self.scene.is_none() && self.gpu.scene_capable
                    {
                        self.scene = Some(gpu::scene::Scene::new(&self.gpu)?);
                    }
                    return Ok(Reply::word(5));
                }
                Ok(Reply::word(1))
            }
            #[cfg(target_os = "android")]
            15 => {
                let read = c.u()?;
                if read > 2 {
                    return Err("invalid scanout readback flag".into());
                }
                let pass = Pass::parse(c, true)?;
                let snapshot_id = if read == 2 {
                    if self.snapshots.values().map(|s| s.bytes()).sum::<usize>()
                        + pass.w as usize * pass.h as usize * 4
                        > TEXTURE_BUDGET
                    {
                        return Err("deferred drawable memory limit".into());
                    }
                    Some(self.id()?)
                } else {
                    None
                };
                let snapshot = scanout_frame(&mut self.scanout, |output| {
                    output.draw(&self.gpu, &pass, &self.psos, &self.resources, read != 0)
                })?;
                match (snapshot, snapshot_id) {
                    (Some(s), Some(id)) => {
                        self.snapshots.insert(id, s);
                        Ok(Reply::word(id))
                    }
                    (Some(s), None) => s.bgra(&self.gpu).map(Reply::Bytes),
                    (None, None) => Ok(Reply::Empty),
                    _ => Err("missing scanout snapshot".into()),
                }
            }
            #[cfg(target_os = "android")]
            17 => {
                let id = c.u()?;
                c.done()?;
                self.snapshots
                    .get(&id)
                    .ok_or("unknown drawable snapshot")?
                    .bgra(&self.gpu)
                    .map(Reply::Bytes)
            }
            16 => {
                c.done()?;
                self.gpu.flush_pipeline_cache();
                #[cfg(target_os = "android")]
                self.drain_scanout()?;
                if let Some(prof) = &mut self.stage_profiler {
                    prof.flush();
                }
                Ok(Reply::Empty)
            }
            20 => {
                let prof_start = self
                    .stage_profiler
                    .as_ref()
                    .map(|_| std::time::Instant::now());
                let packet = gpu::scene::Packet::parse(
                    c,
                    &self.resources,
                    &self.matrices,
                    &self.materials,
                    std::mem::take(&mut self.paint_scratch),
                )?;
                let decode_us = prof_start.map_or(0, |t0| t0.elapsed().as_micros() as u64);
                #[cfg(any(target_os = "android", all(test, target_os = "linux")))]
                if packet.output == 1 && self.ca_receipts && self.scanout.is_none() {
                    return Ok(self.scene_reply(CA_REVOKED));
                }
                #[cfg(not(target_os = "android"))]
                if packet.output == 1 {
                    return Err("layer scanout requires negotiated Android AHB".into());
                }
                #[cfg(target_os = "android")]
                if packet.output == 1
                    && !self.scanout.as_ref().is_some_and(|s| {
                        s.matches(
                            self.guest_pid,
                            packet.frame.extent.width,
                            packet.frame.extent.height,
                        )
                    })
                {
                    return Err("layer scanout requires matching SCANOUT_CONFIG (14)".into());
                }
                #[cfg(target_os = "android")]
                self.reclaim_textures(false)?;
                if self.scene.is_none() {
                    self.scene = Some(gpu::scene::Scene::new(&self.gpu)?);
                }
                let scene = self.scene.as_mut().unwrap();
                scene.prepare(&packet.frame)?;
                let bd_before = self
                    .stage_profiler
                    .as_ref()
                    .map(|_| scene.painter.backdrop_cache_stats());
                let (output, timing) = if packet.output == 0 {
                    let t_submit = prof_start.map(|_| std::time::Instant::now());
                    let pixels = scene.readback(&self.gpu, &packet.frame)?;
                    let sub_us = t_submit.map_or(0, |t| t.elapsed().as_micros() as u64);
                    let timing = stage_profile::SubmitTiming {
                        submit_us: sub_us,
                        ..Default::default()
                    };
                    (pixels, timing)
                } else {
                    #[cfg(target_os = "android")]
                    let timing = {
                        let measure_stage = self.stage_profiler.is_some();
                        let out = self.scanout.as_mut().unwrap();
                        let (completed, stage_us) = match out.layers(
                            &self.gpu,
                            &scene.painter,
                            &packet.frame,
                            body,
                            &self.resources,
                            measure_stage,
                        ) {
                            Ok(result) => result,
                            Err(FrameError::Broken(e))
                                if self.ca_receipts && out.revoked_during_submit(e.as_ref()) =>
                            {
                                self.discard_revoked_scanout()?;
                                return Ok(self.scene_reply(CA_REVOKED));
                            }
                            Err(FrameError::Broken(e)) => {
                                self.scanout.take();
                                return Err(e);
                            }
                            Err(FrameError::Rejected(e)) => return Err(e),
                        };
                        if scene.trace {
                            eprintln!(
                                "CA_SCANOUT serial={} generation={} frame={}",
                                packet.serial, completed.generation, completed.frame
                            );
                        }
                        #[cfg(feature = "yattee-scroll")]
                        let out = self.scanout.as_mut().unwrap();
                        #[cfg(feature = "yattee-scroll")]
                        if let (Some(run), Some(tag)) = (&mut out.scroll, scroll_tag) {
                            if let Some(line) = run.completed(tag, body, completed) {
                                out.record_scroll_receipt(line);
                            }
                        }
                        stage_us
                    };
                    #[cfg(not(target_os = "android"))]
                    let timing = stage_profile::SubmitTiming::default();
                    (vec![], timing)
                };
                if let (Some(prof), Some(t0)) = (&mut self.stage_profiler, prof_start) {
                    let total_us = t0.elapsed().as_micros() as u64;
                    let bd = if let Some(before) = bd_before {
                        let after = scene.painter.backdrop_cache_stats();
                        stage_profile::BackdropDeltas {
                            hits: after.hits.saturating_sub(before.hits) as u32,
                            misses: after.misses.saturating_sub(before.misses) as u32,
                            fallbacks: after
                                .uncached_fallbacks
                                .saturating_sub(before.uncached_fallbacks)
                                as u32,
                        }
                    } else {
                        stage_profile::BackdropDeltas::default()
                    };
                    prof.commit_frame(
                        u64::from(packet.serial),
                        decode_us,
                        timing,
                        total_us,
                        bd,
                    );
                }
                if scene.log_submission(packet.output == 0) {
                    // Same id/geometry list has the same marker across packet frame counters.
                    // This is a hash of submitted content commands, not a scanout pixel hash.
                    let fingerprint = cache::key(&[&body[..8], &body[20..]]);
                    let pixels = if output.is_empty() || !scene.hash_pixels() {
                        String::new()
                    } else {
                        let hash = cache::key(&[&output]);
                        format!(
                            " rendered_bgra={:016x}",
                            u64::from_le_bytes(hash[..8].try_into().unwrap())
                        )
                    };
                    let vibrant = packet
                        .frame
                        .paint
                        .iter()
                        .filter(|p| matches!(p, ioswine_backdrop::scene::Paint::VibrantMask(..)))
                        .count();
                    eprintln!(
                        "IWM2 layer frame={} draws={} output={} pixel_readback={} vibrant={} scene_commands={:016x}{pixels}",
                        packet.serial,
                        packet.frame.paint.len(),
                        packet.output,
                        packet.output == 0,
                        vibrant,
                        u64::from_le_bytes(fingerprint[..8].try_into().unwrap())
                    );
                }
                self.paint_scratch = packet.frame.paint;
                self.paint_scratch.clear();
                #[cfg(target_os = "android")]
                if self.ca_receipts && packet.output == 1 {
                    return Ok(self.scene_reply(0));
                }
                Ok(Reply::Bytes(output))
            }
            21 => {
                let matrix = c.floats::<20>()?;
                c.done()?;
                if !matrix.iter().all(|v| v.is_finite()) {
                    return Err("nonfinite vibrant color matrix".into());
                }
                if self.matrices.len() >= 64 || self.next >= 1 << 24 {
                    return Err("session vibrant matrix limit".into());
                }
                let id = self.id()?;
                self.matrices.insert(id, matrix);
                Ok(Reply::word(id))
            }
            22 => {
                let flags = c.u()?;
                let luma_values = c.floats::<4>()?;
                let [luma_amount, saturation, brightness] = c.floats::<3>()?;
                c.done()?;
                let material = ioswine_backdrop::BackdropMaterial::new(
                    flags,
                    luma_values,
                    luma_amount,
                    saturation,
                    brightness,
                )?;
                if self.materials.len() >= 64 || self.next >= 1 << 24 {
                    return Err("session backdrop material limit".into());
                }
                let id = self.id()?;
                self.materials.insert(id, material);
                Ok(Reply::word(id))
            }
            _ => Err("unsupported operation".into()),
        }
    }
    fn upload_batch(&mut self, mut c: Cursor) -> Result<Reply> {
        if c.0.len() > MAX {
            return Err("oversized texture batch".into());
        }
        let count = c.u()? as usize;
        if !(1..=MAX_BATCH).contains(&count) {
            return Err("invalid texture batch count".into());
        }
        let mut entries = Vec::with_capacity(count);
        let mut bytes = 0;
        for _ in 0..count {
            let (format, w, h, len) = (c.u()?, c.u()?, c.u()?, c.u()? as usize);
            let pixels = c.take(len)?;
            bytes += len; // disjoint slices of one MAX-bounded packet
            entries.push((format, w, h, pixels));
        }
        c.done()?;
        #[cfg(target_os = "android")]
        if self.texture_bytes + bytes > TEXTURE_BUDGET {
            self.reclaim_textures(false)?;
            if self.texture_bytes + bytes > TEXTURE_BUDGET {
                self.reclaim_textures(true)?;
            }
        }
        if self.texture_bytes + bytes > TEXTURE_BUDGET {
            return Err("session texture memory limit".into());
        }
        let last = self.check_ids(count)?;
        let mut images = Vec::with_capacity(count);
        self.resources.try_reserve(count)?;
        let start = self.stage_profiler.as_ref().map(|_| std::time::Instant::now());
        for &(format, w, h, pixels) in &entries {
            match self.gpu.texture(format, w, h, pixels) {
                Ok(image) => images.push(image),
                Err(e) => {
                    for image in &images {
                        self.gpu.cancel_upload(image);
                    }
                    return Err(e);
                }
            }
        }
        if let (Some(prof), Some(start)) = (&mut self.stage_profiler, start) {
            prof.record_upload_batch(count as u32, start.elapsed().as_micros() as u64);
        }
        let mut reply = Vec::with_capacity(count * 4);
        for (id, image) in (self.next + 1..=last).zip(images) {
            #[cfg(all(feature = "yattee-scroll", target_os = "android"))]
            if let Some(s) = self.scanout.as_mut().and_then(|o| o.scroll.as_mut()) {
                let (_, w, h, pixels) = entries[(id - self.next - 1) as usize];
                s.upload(id, w, h, pixels);
            }
            self.resources.insert(id, image);
            reply.extend_from_slice(&id.to_le_bytes());
        }
        self.texture_bytes += bytes;
        self.next = last;
        Ok(Reply::Bytes(reply))
    }
    fn check_ids(&self, count: usize) -> Result<u32> {
        #[cfg(target_os = "android")]
        let snapshots = self.snapshots.len();
        #[cfg(not(target_os = "android"))]
        let snapshots = 0;
        if self.libs.len()
            + self.psos.len()
            + self.kernels.len()
            + self.resources.len()
            + self.matrices.len()
            + self.materials.len()
            + snapshots
            + count
            > 1024
        {
            return Err("session object limit".into());
        }
        self.next
            .checked_add(count as u32)
            .ok_or_else(|| "handle space exhausted".into())
    }
    fn id(&mut self) -> Result<u32> {
        self.next = self.check_ids(1)?;
        Ok(self.next)
    }
}
// Android's gralloc and driver dependencies can register pthread-key destructors
// on the connection thread. Keep both DSOs and their transitive dependencies
// loaded on the listener thread for the lifetime of the serving process.
#[cfg(target_os = "android")]
struct PlatformLibraries {
    _android: libloading::Library,
    _vulkan: libloading::Library,
}
#[cfg(target_os = "android")]
impl PlatformLibraries {
    fn open() -> Result<Self> {
        let driver = std::env::var_os("IOSWINE_VULKAN_HAL").unwrap_or_else(|| "libvulkan.so".into());
        unsafe {
            Ok(Self {
                _android: libloading::Library::new("libandroid.so")?,
                _vulkan: libloading::Library::new(driver)?,
            })
        }
    }
}

#[derive(Default)]
struct WireBody {
    bytes: Vec<u8>,
    small_requests: u8,
}

impl WireBody {
    fn for_read(&mut self, n: usize) -> Result<&mut [u8]> {
        // Keep initialized storage across the small op7/op20 requests between
        // uploads. Age out an idle screen-sized slab; exceptional payloads
        // beyond a 1440x3200 RGBA frame aren't part of the warm working set.
        const SMALL: usize = 1 << 20;
        const WARM: usize = 20 << 20;
        self.small_requests = if n <= SMALL {
            self.small_requests.saturating_add(1)
        } else {
            0
        };
        if (self.bytes.capacity() > WARM && n <= WARM)
            || (self.bytes.capacity() > SMALL && self.small_requests >= 32)
        {
            self.bytes = Vec::new();
        }
        if self.bytes.len() < n {
            self.bytes.try_reserve_exact(n - self.bytes.len())?;
            self.bytes.resize(n, 0);
        }
        Ok(&mut self.bytes[..n])
    }
}

fn serve(stream: UnixStream) -> Result<()> {
    let mut session: Option<Session> = None;
    let result = serve_session(stream, &mut session);
    if let Some(s) = session {
        gpu_pool::POOL.closing();
        gpu_pool::POOL.park(s.into_gpu(), true);
    }
    result
}
fn serve_session(mut stream: UnixStream, session: &mut Option<Session>) -> Result<()> {
    let mut scratch = WireBody::default();
    loop {
        #[cfg(any(target_os = "android", all(test, target_os = "linux")))]
        if let Some(s) = session.as_mut() {
            if !s.wait_for_request(&stream)? {
                continue;
            }
        }
        let mut raw = [0u8; 24];
        let mut got = 0;
        while got < raw.len() {
            match stream.read(&mut raw[got..]) {
                Ok(0) if got == 0 => return Ok(()),
                Ok(0) => return Err(io::Error::from(io::ErrorKind::UnexpectedEof).into()),
                Ok(k) => got += k,
                Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
                Err(e) => return Err(e.into()),
            }
        }
        let mut c = Cursor(&raw);
        let (magic, version, op, n, status, flags) =
            (c.u()?, c.u()?, c.u()?, c.u()? as usize, c.u()?, c.u()?);
        if !((magic == MAGIC && version == 1 && op <= 8)
            || (magic == MAGIC2 && version == 2 && op >= 9))
            || n > MAX
            || status != 0
            || flags != 0
        {
            return Err("invalid Metal wire header".into());
        }
        let body = scratch.for_read(n)?;
        stream.read_exact(body)?;
        let result = match (&mut *session, op) {
            (None, 1) if n == 0 => gpu_pool::POOL.take(Gpu::open).map(|adopted| {
                let gpu = adopted.gpu;
                let identity = format!(
                    "{} upload-batch-v1 metal-087-v1 vertex-input-v1 scene-half-turn-v1 scene-affine-v1 metal-mrt-v1 scanout-timing-v1 scene-vibrant-over-v1",
                    gpu.identity
                ).into_bytes();
                if adopted.reused {
                    eprintln!("IWM1 device reused: {}", gpu.identity);
                } else {
                    eprintln!("IWM1 device: {}", gpu.identity);
                }
                *session = Some(Session {
                    #[cfg(any(target_os = "android", all(test, target_os = "linux")))]
                    scanout: None,
                    #[cfg(any(target_os = "android", all(test, target_os = "linux")))]
                    ca_receipts: false,
                    #[cfg(any(target_os = "android", all(test, target_os = "linux")))]
                    ca_timing: false,
                    #[cfg(any(target_os = "android", all(test, target_os = "linux")))]
                    idle: IdleMaintenance::default(),
                    #[cfg(target_os = "android")]
                    snapshots: HashMap::new(),
                    #[cfg(target_os = "android")]
                    guest_pid: gpu::scanout::peer_pid(&stream).unwrap_or(0),
                    #[cfg(all(feature = "yattee-scroll", target_os = "android"))]
                    scroll_socket: stream
                        .local_addr()
                        .ok()
                        .and_then(|a| a.as_pathname().map(PathBuf::from))
                        .unwrap_or_default(),
                    #[cfg(all(feature = "yattee-scroll", target_os = "android"))]
                    scroll_tag: None,
                    scene: None,
                    paint_scratch: Vec::new(),
                    libs: HashMap::new(),
                    psos: HashMap::new(),
                    kernels: HashMap::new(),
                    resources: HashMap::new(),
                    texture_bytes: 0,
                    #[cfg(target_os = "android")]
                    retired: Vec::new(),
                    matrices: HashMap::new(),
                    materials: HashMap::new(),
                    stage_profiler: stage_profile::StageProfiler::from_env(),
                    gpu,
                    next: 0,
                });
                Reply::Bytes(identity)
            }),
            (Some(s), op) => {
                let r = s.dispatch_reply(op, body);
                #[cfg(any(target_os = "android", all(test, target_os = "linux")))]
                s.idle.note_activity();
                r
            }
            _ => Err("HELLO required".into()),
        };
        let (status, reply) = match result {
            Ok(v) => (0, v),
            Err(e) => {
                let mut reason = e.to_string();
                if (0x8700..=0x870e).contains(&op) && reason.len() > 511 {
                    reason.truncate(reason.floor_char_boundary(511));
                }
                eprintln!("IWM1 op={op}: {reason}");
                (1, Reply::Bytes(reason.into_bytes()))
            }
        };
        // Most replies on the upload/release path are either a handle or empty.
        // Send the whole small reply in one write without copying readback frames.
        let reply = reply.bytes();
        let mut hdr = [0u8; 24 + MAX_BATCH * 4];
        for (i, v) in [magic, version, op, reply.len() as u32, status, 0]
            .into_iter()
            .enumerate()
        {
            hdr[i * 4..(i + 1) * 4].copy_from_slice(&v.to_le_bytes());
        }
        if reply.len() <= hdr.len() - 24 {
            hdr[24..24 + reply.len()].copy_from_slice(reply);
            stream.write_all(&hdr[..24 + reply.len()])?;
        } else {
            stream.write_all(&hdr[..24])?;
            stream.write_all(reply)?;
        }
    }
}
struct ActiveSession(Arc<AtomicUsize>);

impl ActiveSession {
    fn acquire(count: &Arc<AtomicUsize>) -> Option<Self> {
        let previous = count.fetch_add(1, Ordering::Relaxed);
        let guard = Self(Arc::clone(count));
        // A refused connection drops its guard (and count) immediately.
        (previous < 8).then_some(guard)
    }
}

impl Drop for ActiveSession {
    fn drop(&mut self) {
        self.0.fetch_sub(1, Ordering::Relaxed);
    }
}

fn main() -> Result<()> {
    let path = PathBuf::from(
        std::env::args_os()
            .nth(1)
            .ok_or("usage: metal-helper SOCKET")?,
    );
    #[cfg(target_os = "android")]
    if path.as_os_str() == "--ahb-headless" || path.as_os_str() == "--ahb-scene-headless" {
        return gpu::scanout::headless(path.as_os_str() == "--ahb-scene-headless");
    }
    // Permissions must already exclude other users while a connect can queue.
    extern "C" {
        fn umask(mask: u32) -> u32;
    }
    unsafe {
        umask(0o077);
    }
    #[cfg(target_os = "android")]
    if std::env::var_os("IOSWINE_METAL_CACHE_DIR").is_none() {
        std::env::set_var(
            "IOSWINE_METAL_CACHE_DIR",
            path.with_file_name("metal-cache"),
        );
    }
    #[cfg(target_os = "android")]
    let _platform_libraries = PlatformLibraries::open()?;
    let listener = UnixListener::bind(&path)?;
    std::fs::set_permissions(&path, std::fs::Permissions::from_mode(0o600))?;
    eprintln!("IWM1 listening: {}", path.display());
    let active = Arc::new(AtomicUsize::new(0));
    for sock in listener.incoming() {
        let sock = match sock {
            Ok(sock) => sock,
            Err(e)
                if matches!(
                    e.kind(),
                    io::ErrorKind::Interrupted | io::ErrorKind::ConnectionAborted
                ) =>
            {
                continue
            }
            Err(e) => {
                eprintln!("Metal accept: {e}");
                std::thread::sleep(std::time::Duration::from_millis(100));
                continue;
            }
        };
        let Some(guard) = ActiveSession::acquire(&active) else {
            continue;
        };
        if let Err(e) = std::thread::Builder::new()
            .stack_size(16 << 20)
            .spawn(move || {
                let _guard = guard;
                if let Err(e) = serve(sock) {
                    eprintln!("Metal connection: {e}")
                }
            })
        {
            eprintln!("Metal connection thread: {e}");
        }
    }
    Ok(())
}
#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn session_slots_return_on_spawn_failure_and_unwind() {
        let count = Arc::new(AtomicUsize::new(0));
        let guards: Vec<_> = (0..7)
            .map(|_| ActiveSession::acquire(&count).unwrap())
            .collect();
        let last = ActiveSession::acquire(&count).unwrap();
        assert!(ActiveSession::acquire(&count).is_none());
        // Builder::spawn drops its captured closure if no thread can be created.
        let unstarted = move || drop(last);
        drop(unstarted);
        let replacement = ActiveSession::acquire(&count).unwrap();
        assert!(std::panic::catch_unwind(move || {
            let _slot = replacement;
            panic!("session failed");
        })
        .is_err());
        assert_eq!(count.load(Ordering::Relaxed), 7);
        drop(guards);
        assert_eq!(count.load(Ordering::Relaxed), 0);
    }

    #[test]
    fn rejected_frame_preserves_generation_but_submit_failure_revokes_it() {
        let (reader, writer) = UnixStream::pair().unwrap();
        let mut output = Some((42, Some(writer)));
        let render = |slot: &mut (u64, Option<UnixStream>), pass: &Pass| {
            pass.validate_scanout(16, 16)
                .map_err(FrameError::Rejected)?;
            let mut socket = slot.1.take().unwrap();
            socket.write_all(b"frame").map_err(Box::<dyn Error>::from)?;
            Ok(slot.0)
        };
        let packet = words(&[15, 16, 2, 1, 0, 0, 0, 0]);
        let mut pass = Pass::parse(Cursor(&packet), true).unwrap();
        assert!(scanout_frame(&mut output, |slot| render(slot, &pass)).is_err());
        let scratch: Result<()> = scanout_frame(&mut output, |_| {
            Err(FrameError::recording(ioswine_backdrop::Error::Input("coverage clip scratch limit").into()))
        });
        assert!(scratch.is_err());
        pass.w = 16;
        assert_eq!(
            scanout_frame(&mut output, |slot| render(slot, &pass)).unwrap(),
            42
        );
        let mut bytes = vec![];
        (&reader).read_to_end(&mut bytes).unwrap();
        assert_eq!(bytes, b"frame");
        let result: Result<()> = scanout_frame(&mut output, |_| {
            Err(Box::<dyn Error>::from("presenter write failed").into())
        });
        assert!(result.is_err());
        assert!(output.is_none());
    }
    #[test]
    fn invalid_source() {
        assert!(Lib::source(b"vertex float4 fn( ;").is_err());
    }
    #[test]
    fn invalid_metallib() {
        assert!(metal2vulkan::library::Library::from_metallib(b"MTLBbad").is_err());
    }
    #[test]
    fn air_metallib_renders_on_vulkan() -> Result<()> {
        let library = include_bytes!(concat!(env!("OUT_DIR"), "/colored.metallib"));
        let mut s = Session {
            #[cfg(any(target_os = "android", all(test, target_os = "linux")))]
            scanout: None,
            #[cfg(any(target_os = "android", all(test, target_os = "linux")))]
            ca_receipts: false,
            #[cfg(any(target_os = "android", all(test, target_os = "linux")))]
            ca_timing: false,
            #[cfg(any(target_os = "android", all(test, target_os = "linux")))]
            idle: IdleMaintenance::default(),
            #[cfg(target_os = "android")]
            snapshots: HashMap::new(),
            #[cfg(target_os = "android")]
            guest_pid: 0,
            #[cfg(all(feature = "yattee-scroll", target_os = "android"))]
            scroll_socket: PathBuf::new(),
            #[cfg(all(feature = "yattee-scroll", target_os = "android"))]
            scroll_tag: None,
            scene: None,
            paint_scratch: Vec::new(),
            libs: HashMap::new(),
            psos: HashMap::new(),
            kernels: HashMap::new(),
            resources: HashMap::new(),
            texture_bytes: 0,
            #[cfg(target_os = "android")]
            retired: Vec::new(),
            matrices: HashMap::new(),
            materials: HashMap::new(),
            stage_profiler: None,
            gpu: Gpu::open()?,
            next: 0,
        };
        let lib = u32::from_le_bytes(s.dispatch(3, library)?.try_into().unwrap());
        let mut req = words(&[80, lib, lib, 14]);
        req.extend(b"colored_vertexcolored_fragment");
        let p = u32::from_le_bytes(s.dispatch(5, &req)?.try_into().unwrap());
        let mut pass = words(&[8, 8, 2, 1, 0, 0, 0, 1f32.to_bits(), p, 3, 0, 3, 0, 0, 8, 8]);
        pass.extend(floats(&[0., 0., 8., 8., 0., 1.]));
        pass.extend(words(&[2, 1, 0, 24]));
        pass.extend(floats(&[-1., -1., 3., -1., -1., 3.]));
        pass.extend(words(&[1, 1, 48]));
        pass.extend(floats(&[0., 1., 0., 1.].repeat(3)));
        assert_eq!(s.dispatch(6, &pass)?, [0, 255, 0, 255].repeat(64));
        #[cfg(feature = "yattee-scroll")]
        {
            // Production op 21 (IW_VIBRANT_MATRIX) and op 22 are never intercepted as scroll opcodes.
            let err21 = s.dispatch(21, &[0u8; 36]).unwrap_err().to_string();
            assert!(!err21.contains("scroll"), "op 21 intercepted: {err21}");
            if let Err(e) = s.dispatch(21, &[0u8; 80]) {
                assert!(!e.to_string().contains("scroll"), "op 21 intercepted: {e}");
            }
            let err22 = s.dispatch(22, &[0u8; 16]).unwrap_err().to_string();
            assert!(!err22.contains("scroll"), "op 22 intercepted: {err22}");
            assert_eq!(
                s.dispatch(scroll_revision::IW_SCROLL_TAGGED_SCENE, &[0u8; 8])
                    .unwrap_err()
                    .to_string(),
                "invalid scroll capture"
            );
            assert_eq!(
                s.dispatch(scroll_revision::IW_SCROLL_TAGGED_SCENE, &[0u8; 36])
                    .unwrap_err()
                    .to_string(),
                "inactive scroll capture"
            );
            assert_eq!(
                s.dispatch(scroll_revision::IW_SCROLL_SESSION, &[0u8; 16])
                    .unwrap_err()
                    .to_string(),
                "invalid scroll session"
            );
        }
        Ok(())
    }
    fn floats(v: &[f32]) -> Vec<u8> {
        v.iter().flat_map(|n| n.to_le_bytes()).collect()
    }
    fn words(v: &[u32]) -> Vec<u8> {
        v.iter().flat_map(|n| n.to_le_bytes()).collect()
    }
    #[test]
    fn invalid_pass() {
        for w in [0, 1, u32::MAX] {
            let b: Vec<u8> = [w, 1, 1, 1, 0, 0, 0, 0]
                .into_iter()
                .flat_map(u32::to_le_bytes)
                .collect();
            assert!(Pass::parse(Cursor(&b), false).is_err())
        }
    }

    pub(super) fn test_session() -> Result<Session> {
        Ok(Session {
            #[cfg(any(target_os = "android", all(test, target_os = "linux")))]
            scanout: None,
            #[cfg(any(target_os = "android", all(test, target_os = "linux")))]
            ca_receipts: false,
            #[cfg(any(target_os = "android", all(test, target_os = "linux")))]
            ca_timing: false,
            #[cfg(any(target_os = "android", all(test, target_os = "linux")))]
            idle: IdleMaintenance::default(),
            #[cfg(target_os = "android")]
            snapshots: HashMap::new(),
            #[cfg(target_os = "android")]
            guest_pid: 0,
            #[cfg(all(feature = "yattee-scroll", target_os = "android"))]
            scroll_socket: PathBuf::new(),
            #[cfg(all(feature = "yattee-scroll", target_os = "android"))]
            scroll_tag: None,
            scene: None,
            paint_scratch: Vec::new(),
            libs: HashMap::new(),
            psos: HashMap::new(),
            kernels: HashMap::new(),
            resources: HashMap::new(),
            texture_bytes: 0,
            #[cfg(target_os = "android")]
            retired: Vec::new(),
            matrices: HashMap::new(),
            materials: HashMap::new(),
            stage_profiler: None,
            gpu: Gpu::open()?,
            next: 0,
        })
    }

    #[test]
    fn batch_commits_in_order_and_releases_all_gpu_staging() -> Result<()> {
        let mut s = test_session()?;
        let request = words(&[2, 80, 1, 1, 4, 0xff0000ff, 70, 2, 1, 8, 0xff00ff00, 0xff00ff00]);
        assert_eq!(s.dispatch(OP_UPLOAD_BATCH, &request)?, words(&[1, 2]));
        assert_eq!((s.resources[&1].bytes, s.resources[&2].bytes), (4, 8));
        assert_eq!((s.texture_bytes, s.gpu.pending_upload_count()), (12, 2));
        let quad = |id, x| {
            let bounds = [x, 0., 1., 1.];
            draw_rec(2, id, bounds, bounds, [0.; 4], [0., 0., 1., 1.], [0.; 4], 1., 0., 0.)
        };
        let result = s.dispatch(20, &scene_packet(2, 1, &[quad(1, 0.), quad(2, 1.)]))?;
        assert_eq!(result, [255, 0, 0, 255, 0, 255, 0, 255]);
        s.dispatch(7, &words(&[1]))?;
        s.dispatch(7, &words(&[2]))?;
        assert_eq!((s.texture_bytes, s.gpu.pending_upload_count()), (0, 0));
        Ok(())
    }
    #[cfg(target_os = "linux")]
    #[test]
    fn iwc1_declined_revokes_without_session_drop() -> Result<()> {
        use std::os::unix::net::UnixDatagram;
        let mut s = test_session()?;
        s.ca_receipts = true;
        let texture = s.dispatch(10, &words(&[80, 1, 1, 0xff224466]))?;
        let quad = [0., 0., 1., 1.];
        let texture = u32::from_le_bytes(texture.try_into().unwrap());
        let draw = draw_rec(2, texture, quad, quad, [0.; 4], quad, [0.; 4], 1., 0., 0.);
        let readback = scene_packet(1, 1, &[draw]);
        let pixels = [0x66, 0x44, 0x22, 0xff];
        assert_eq!(s.dispatch(20, &readback)?, pixels);
        let mut scanout = readback.clone();
        scanout[12..16].copy_from_slice(&1u32.to_le_bytes());
        let (guest, _client) = UnixStream::pair()?;

        for decline in [true, false] {
            let (mut peer, remote) = presenter_wire_tests::headless_peer()?;
            peer.sent(1)?;
            s.scanout = Some(peer);
            let remote = UnixDatagram::from(remote);
            if decline {
                // Match serve()'s terminal packet; keep the peer open so this
                // exercises DECLINED itself, independently of a later EOF.
                let mut packet = words(&[0x31435749, 0x83, 1]);
                packet.resize(56, 0);
                assert_eq!(remote.send(&packet)?, packet.len());
            } else {
                drop(remote);
            }
            assert!(s.wait_for_request(&guest)?);
            assert!(s.scanout.is_none());
            assert_eq!(s.dispatch(20, &scanout)?, words(&[CA_REVOKED]));
            assert_eq!(s.dispatch(20, &readback)?, pixels);
        }
        Ok(())
    }

    #[cfg(target_os = "linux")]
    #[test]
    fn timing_clients_get_presenter_timeline_with_every_disposition() -> Result<()> {
        let mut s = test_session()?;
        s.ca_receipts = true;
        assert_eq!(s.scene_reply(0).bytes(), &words(&[0])[..]);
        s.ca_timing = true;
        let expect = |d: u32, held: u32, latch: i64, period: i64| {
            let mut b = words(&[d, held]);
            b.extend(latch.to_le_bytes());
            b.extend(period.to_le_bytes());
            b
        };
        assert_eq!(s.scene_reply(CA_REVOKED).bytes(), &expect(CA_REVOKED, 0, 0, 0)[..]);
        let (mut peer, _remote) = presenter_wire_tests::headless_peer()?;
        peer.sent(1)?;
        for i in 1..=8i64 {
            peer.clock.latched(5_000_000_000 + i * 16_666_667);
        }
        s.scanout = Some(peer);
        assert_eq!(s.scene_reply(0).bytes(), &expect(0, 1 | 1 << 16, 5_133_333_336, 16_666_667)[..]);
        Ok(())
    }

    #[test]
    fn failed_batch_keeps_preexisting_handle_and_no_partial_uploads() -> Result<()> {
        let mut s = test_session()?;
        s.dispatch(10, &words(&[80, 1, 1, 123]))?;
        // Bad second format fails after staging the first image.
        for body in [words(&[2, 80, 1, 1, 4, 0, 999, 1, 1, 4, 0]),
                     words(&[0]), words(&[65]), words(&[1, 80, 1, 1, u32::MAX]),
                     words(&[1, 80, 1, 1, 4, 0, 111])] {
            assert!(s.dispatch(OP_UPLOAD_BATCH, &body).is_err());
            assert_eq!((s.resources.len(), s.texture_bytes, s.next, s.gpu.pending_upload_count()), (1, 4, 1, 1));
        }
        let body = words(&[2, 80, 1, 1, 4, 0, 80, 1, 1, 4, 0]);
        s.texture_bytes = TEXTURE_BUDGET - 4;
        assert!(s.dispatch(OP_UPLOAD_BATCH, &body).is_err());
        assert_eq!(s.texture_bytes, TEXTURE_BUDGET - 4);
        s.texture_bytes = TEXTURE_BUDGET - 8;
        assert_eq!(s.dispatch(OP_UPLOAD_BATCH, &body)?, words(&[2, 3]));
        assert_eq!(s.texture_bytes, TEXTURE_BUDGET);
        Ok(())
    }

    fn scene_packet(w: u32, h: u32, draws: &[Vec<u8>]) -> Vec<u8> {
        let mut p = words(&[w, h, draws.len() as u32, 0, 1]);
        for d in draws {
            p.extend_from_slice(d);
        }
        p
    }

    #[allow(clippy::too_many_arguments)]
    fn draw_rec(
        kind: u32,
        texture: u32,
        dst: [f32; 4],
        clip: [f32; 4],
        mask: [f32; 4],
        uv: [f32; 4],
        rgba: [f32; 4],
        opacity: f32,
        corner: f32,
        sigma: f32,
    ) -> Vec<u8> {
        let mut out = words(&[kind, texture]);
        for r in [dst, clip, mask, uv, rgba] {
            out.extend(floats(&r));
        }
        out.extend(floats(&[opacity, corner, sigma]));
        assert_eq!(out.len(), 100);
        out
    }

    #[test]
    fn wire_body_reuses_initialized_upload_bytes_between_short_requests() -> Result<()> {
        let mut body = WireBody::default();
        let n = 1 << 21;
        let large = body.for_read(n)?;
        large[n - 1] = 77;
        let ptr = large.as_ptr();
        assert_eq!(body.for_read(4)?.len(), 4);
        let again = body.for_read(n)?;
        assert_eq!(again.as_ptr(), ptr);
        assert_eq!(again[n - 1], 77);
        for _ in 0..32 {
            body.for_read(100)?;
        }
        assert!(body.bytes.capacity() <= 1 << 20);
        Ok(())
    }

    #[test]
    fn alternating_uploads_and_clipped_scene_frames_are_byte_exact() -> Result<()> {
        let mut s = test_session()?;
        for i in 0..12u8 {
            let width = if i % 2 == 0 { 9 } else { 4 };
            let pixel = [i * 13, 177 - i, i + 23, 255];
            let mut request = words(&[80, width, 7]);
            request.extend(pixel.repeat(width as usize * 7));
            let id = u32::from_le_bytes(s.dispatch(10, &request)?.try_into().unwrap());
            let area = [0., 0., width as f32, 7.];
            let draw = |clip| {
                draw_rec(2, id, area, clip, [0.; 4], [0., 0., 1., 1.], [0.; 4], 1., 0., 0.)
            };
            let tiles = [draw([0., 0., 2., 7.]), draw([2., 0., 7., 7.])];
            let pixels = s.dispatch(20, &scene_packet(9, 7, &tiles))?;
            let mut row = pixel.repeat(width as usize);
            row.resize(9 * 4, 0);
            assert_eq!(pixels, row.repeat(7), "frame {i}");
            s.dispatch(7, &id.to_le_bytes())?;
        }
        Ok(())
    }

    #[test]
    fn half_turn_image_and_coverage_readback() -> Result<()> {
        let mut s = test_session()?;
        let texels = [[0, 0, 0, 0], [20, 0, 0, 255], [0, 60, 0, 255], [0, 0, 90, 255]];
        let mut upload = words(&[80, 2, 2]);
        upload.extend(texels.concat());
        let id = u32::from_le_bytes(s.dispatch(10, &upload)?.try_into().unwrap());
        let full = [0., 0., 2., 2.];
        let zero = [0.; 4];
        let turned = [1., 1., -1., -1.];
        let image = draw_rec(2, id, full, full, zero, turned, zero, 1., 0., 0.);
        let pixels = s.dispatch(20, &scene_packet(2, 2, &[image]))?;
        assert_eq!(pixels, [texels[3], texels[2], texels[1], texels[0]].concat());
        // Stretch the right column across the draw. Its left neighbor must
        // never bleed in, even with reversed UVs or a sub-texel-wide crop.
        for uv in [[1., 1., -0.5, -1.], [0.875, 1., -0.25, -1.]] {
            let crop = draw_rec(2, id, full, full, zero, uv, zero, 1., 0., 0.);
            let pixels = s.dispatch(20, &scene_packet(2, 2, &[crop]))?;
            assert_eq!(pixels, [texels[3], texels[3], texels[1], texels[1]].concat());
        }
        let coverage = draw_rec(7, id, full, full, zero, turned, zero, 1., 0., 0.);
        let white = draw_rec(1, 0, full, full, zero, zero, [1.; 4], 1., 0., 0.);
        let end = draw_rec(8, 0, zero, zero, zero, zero, zero, 1., 0., 0.);
        let masked = s.dispatch(20, &scene_packet(2, 2, &[coverage, white, end]))?;
        assert_eq!(masked, [[255; 4], [255; 4], [255; 4], [0; 4]].concat());
        Ok(())
    }

    #[test]
    fn clipped_blur_matches_full_frame_reference_on_reused_canvas() -> Result<()> {
        let mut s = test_session()?;
        let (w, h) = (173, 79);
        let mut request = words(&[80, w, h]);
        for i in 0..w * h {
            request.extend([(i * 37) as u8, (i * 97) as u8, (i * 53) as u8, 255]);
        }
        let tex = u32::from_le_bytes(s.dispatch(10, &request)?.try_into().unwrap());
        let full = [0., 0., w as f32, h as f32];
        let image = draw_rec(2, tex, full, full, [0.; 4], [0., 0., 1., 1.], [0.; 4], 1., 0., 0.);
        let plain = s.dispatch(20, &scene_packet(w, h, std::slice::from_ref(&image)))?;
        for sigma in [3., 12., 28.] {
            let blur = |clip| draw_rec(3, 0, full, clip, [0.; 4], [0.; 4], [0.; 4], 1., 0., sigma);
            let blurred = s.dispatch(20, &scene_packet(w, h, &[image.clone(), blur(full)]))?;
            for [x, y, width, height] in [[47, 19, 9, 23], [134, 31, 39, 48], [0, 0, 5, 7]] {
                let clip = [x, y, width, height].map(|v| v as f32);
                let result = s.dispatch(20, &scene_packet(w, h, &[image.clone(), blur(clip)]))?;
                let mut expected = plain.clone();
                for row in y..y + height {
                    let start = ((row * w + x) * 4) as usize;
                    let span = start..start + width as usize * 4;
                    expected[span.clone()].copy_from_slice(&blurred[span]);
                }
                assert!(result == expected, "sigma={sigma} clip={clip:?}");
            }
        }
        Ok(())
    }

    #[test]
    fn opaque_background_clear_matches_drawn_pixels() -> Result<()> {
        let mut session = test_session()?;
        let full = [0., 0., 11., 7.];
        for rgb in [
            [0., 1., 0.5],
            [0.13, 0.84, 0.42],
            [0.5 / 255., 1.5 / 255., 254.5 / 255.],
        ] {
            let solid = |clip| {
                draw_rec(
                    1,
                    0,
                    full,
                    clip,
                    [0.; 4],
                    [0.; 4],
                    [rgb[0], rgb[1], rgb[2], 1.],
                    1.,
                    0.,
                    0.,
                )
            };
            let folded = session.dispatch(20, &scene_packet(11, 7, &[solid(full)]))?;
            // Neither half is eligible for folding; both use the solid fragment shader.
            let drawn = session.dispatch(
                20,
                &scene_packet(11, 7, &[solid([0., 0., 5., 7.]), solid([5., 0., 6., 7.])]),
            )?;
            assert_eq!(folded, drawn, "{rgb:?}");
        }
        Ok(())
    }

    #[test]
    fn vibrant_matrix_wire_and_limits() -> Result<()> {
        let mut s = test_session()?;
        // Real Aidoku/Feather 23G90 measured matrix (IEEE-754 hex bits, row-major m11..m45).
        let aidoku_bits: [u32; 20] = [
            0x3f99ba5e, 0xbf1670b0, 0xbde82060, 0x00000000, 0x3dcccccd,
            0xbe98fbca, 0x3f69bd51, 0xbde9fb61, 0x00000000, 0x3dcccccd,
            0xbe99728a, 0xbf1617a0, 0x3fb16873, 0x00000000, 0x3dcccccd,
            0x00000000, 0x00000000, 0x00000000, 0x3f800000, 0x00000000,
        ];
        let aidoku: [f32; 20] = aidoku_bits.map(f32::from_bits);
        let aidoku_bytes = floats(&aidoku);

        // Bad lengths rejected before mutating handles.
        for bad_len in [0usize, 4, 76, 79, 81, 84] {
            assert!(s.dispatch(21, &vec![0u8; bad_len]).is_err());
        }
        assert_eq!(s.next, 0);

        // Non-finite coefficients rejected.
        for bad in [f32::NAN, f32::INFINITY, f32::NEG_INFINITY] {
            for idx in [0usize, 4, 15, 19] {
                let mut m = aidoku;
                m[idx] = bad;
                assert!(s.dispatch(21, &floats(&m)).is_err());
            }
        }
        assert_eq!(s.next, 0);

        // Register real matrix -> handle 1; op7 must reject releasing it and keep it alive.
        let m1 = u32::from_le_bytes(s.dispatch(21, &aidoku_bytes)?.try_into().unwrap());
        assert_eq!(m1, 1);
        assert!(s.dispatch(7, &m1.to_le_bytes()).is_err());
        assert!(s.matrices.contains_key(&m1));

        // Upload a 4x4 premultiplied BGRA8 icon (half alpha=255, half alpha=0, arbitrary RGB).
        let mut icon = Vec::with_capacity(4 * 4 * 4);
        for y in 0..4 {
            for x in 0..4 {
                icon.extend_from_slice(if x < 2 {
                    &[200, 10, 50, 255]
                } else {
                    &[0, 0, 0, 0]
                });
            }
            let _ = y;
        }
        let mut tex_req = words(&[80, 4, 4]);
        tex_req.extend_from_slice(&icon);
        let tex = u32::from_le_bytes(s.dispatch(10, &tex_req)?.try_into().unwrap());
        let sampler = u32::from_le_bytes(
            s.dispatch(11, &words(&[0, 0, 0, 0]))?
                .try_into()
                .unwrap(),
        );

        // Render Aidoku vibrant matrix over opaque white SOLID with NO prior BACKDROP record.
        let full = [0., 0., 4., 4.];
        let unit = [0., 0., 1., 1.];
        let white = draw_rec(1, 0, full, full, [0.; 4], [0.; 4], [1., 1., 1., 1.], 1., 0., 0.);
        let vibrant = draw_rec(5, tex, full, full, [0.; 4], unit, [m1 as f32, 1., 0., 0.], 1., 0., 0.);
        let out = s.dispatch(20, &scene_packet(4, 4, &[white.clone(), vibrant]))?;
        assert_eq!(out.len(), 64);
        // On opaque white (1,1,1,1), Aidoku row sums = 0.5 + 0.1 = 0.6 -> 153/255.
        for y in 0..4 {
            for x in 0..4 {
                let px = &out[(y * 4 + x) * 4..(y * 4 + x + 1) * 4];
                if x < 2 {
                    assert_eq!(px, &[153, 153, 153, 255], "vibrant pixel ({x},{y})");
                } else {
                    assert_eq!(px, &[255, 255, 255, 255], "uncovered pixel ({x},{y})");
                }
            }
        }

        // Negative kind 5 controls (including with opacity=0 and offscreen clip).
        let bad_draws = [
            draw_rec(5, tex, full, full, [0.; 4], unit, [999., 1., 0., 0.], 1., 0., 0.),
            draw_rec(5, tex, full, full, [0.; 4], unit, [0., 1., 0., 0.], 1., 0., 0.),
            draw_rec(5, tex, full, full, [0.; 4], unit, [-1., 1., 0., 0.], 1., 0., 0.),
            draw_rec(5, tex, full, full, [0.; 4], unit, [1.5, 1., 0., 0.], 1., 0., 0.),
            draw_rec(5, tex, full, full, [0.; 4], unit, [16_777_218., 1., 0., 0.], 1., 0., 0.),
            draw_rec(5, tex, full, full, [0.; 4], unit, [f32::NAN, 1., 0., 0.], 1., 0., 0.),
            draw_rec(5, tex, full, full, [0.; 4], unit, [m1 as f32, 0., 0., 0.], 1., 0., 0.),
            draw_rec(5, tex, full, full, [0.; 4], unit, [m1 as f32, 3., 0., 0.], 1., 0., 0.),
            draw_rec(5, tex, full, full, [0.; 4], unit, [m1 as f32, 1., 0.1, 0.], 1., 0., 0.),
            draw_rec(5, tex, full, full, [0.; 4], unit, [m1 as f32, 1., 0., -0.5], 1., 0., 0.),
            draw_rec(5, tex, full, full, [0.; 4], unit, [m1 as f32, 1., 0., 0.], 1., 0., 1.),
            draw_rec(5, 0, full, full, [0.; 4], unit, [m1 as f32, 1., 0., 0.], 1., 0., 0.),
            draw_rec(5, sampler, full, full, [0.; 4], unit, [m1 as f32, 1., 0., 0.], 1., 0., 0.),
            draw_rec(5, m1, full, full, [0.; 4], unit, [m1 as f32, 1., 0., 0.], 1., 0., 0.),
            draw_rec(5, tex, full, full, [0.; 4], unit, [tex as f32, 1., 0., 0.], 1., 0., 0.),
            // Bad kind 5 must still fail even at opacity=0 or offscreen clip.
            draw_rec(5, tex, full, full, [0.; 4], unit, [m1 as f32, 0., 0., 0.], 0., 0., 0.),
            draw_rec(5, tex, full, [10., 10., 4., 4.], [0.; 4], unit, [999., 1., 0., 0.], 1., 0., 0.),
        ];
        for bad in bad_draws {
            assert!(s.dispatch(20, &scene_packet(4, 4, &[bad])).is_err());
        }

        // Valid zero-opacity or offscreen kind 5 leaves base untouched.
        let zero_op = draw_rec(5, tex, full, full, [0.; 4], unit, [m1 as f32, 1., 0., 0.], 0., 0., 0.);
        let offscreen = draw_rec(5, tex, full, [10., 10., 4., 4.], [0.; 4], unit, [m1 as f32, 1., 0., 0.], 1., 0., 0.);
        assert_eq!(
            s.dispatch(20, &scene_packet(4, 4, &[white.clone(), zero_op, offscreen]))?,
            [255, 255, 255, 255].repeat(16)
        );

        // Max 64 matrices per session; 65th rejected.
        for _ in 1..64 {
            let h = u32::from_le_bytes(s.dispatch(21, &aidoku_bytes)?.try_into().unwrap());
            assert!((1..=(1 << 24)).contains(&h));
        }
        assert_eq!(s.matrices.len(), 64);
        assert!(s.dispatch(21, &aidoku_bytes).is_err());

        // Handle boundary [1, 2^24]: 2^24 succeeds, 2^24 + 1 is rejected.
        let mut cap = test_session()?;
        cap.next = (1 << 24) - 1;
        let max_id = u32::from_le_bytes(cap.dispatch(21, &aidoku_bytes)?.try_into().unwrap());
        assert_eq!(max_id, 1 << 24);
        assert!(cap.dispatch(21, &aidoku_bytes).is_err());
        assert_eq!(cap.next, 1 << 24);

        // Matrices count against the 1024 session object cap.
        let mut obj_cap = test_session()?;
        for _ in 0..1023 {
            let _ = obj_cap.dispatch(11, &words(&[0, 0, 0, 0]))?;
        }
        let last = u32::from_le_bytes(obj_cap.dispatch(21, &aidoku_bytes)?.try_into().unwrap());
        assert_eq!(last, 1024);
        assert!(obj_cap.dispatch(21, &aidoku_bytes).is_err());
        assert!(obj_cap.dispatch(11, &words(&[0, 0, 0, 0])).is_err());
        Ok(())
    }

    fn material_req(
        flags: u32,
        luma_values: [f32; 4],
        luma_amount: f32,
        saturation: f32,
        brightness: f32,
    ) -> Vec<u8> {
        let mut out = flags.to_le_bytes().to_vec();
        out.extend(floats(&luma_values));
        out.extend(floats(&[luma_amount, saturation, brightness]));
        assert_eq!(out.len(), 32);
        out
    }

    #[test]
    fn backdrop_material_wire_and_limits() -> Result<()> {
        let mut s = test_session()?;
        // Real live zeus Yattee scrolled nav-bar parameters.
        let yattee = material_req(0x7, [0.80, 0.90, 1.10, 0.825], 0.75, 1.1, 0.1);

        // Bad lengths rejected before mutating handles.
        for bad_len in [0usize, 4, 16, 31, 33, 36] {
            assert!(s.dispatch(22, &vec![0u8; bad_len]).is_err());
        }
        assert_eq!(s.next, 0);

        // Invalid flags, non-canonical unused fields, out-of-range and non-finite parameters.
        let bad_mats = [
            material_req(0x0, [0.0; 4], 0.0, 1.0, 0.0),
            material_req(0x8, [0.0; 4], 0.0, 1.0, 0.0),
            material_req(0xf, [0.80, 0.90, 1.10, 0.825], 0.75, 1.1, 0.1),
            material_req(0x2, [0.1, 0.0, 0.0, 0.0], 0.0, 1.1, 0.0),
            material_req(0x2, [0.0; 4], 0.1, 1.1, 0.0),
            material_req(0x1, [0.80, 0.90, 1.10, 0.825], 0.75, 1.1, 0.0),
            material_req(0x1, [0.80, 0.90, 1.10, 0.825], 0.75, 1.0, 0.1),
            material_req(0x4, [0.0; 4], 0.0, 1.2, 0.1),
            material_req(0x1, [-4.01, 0.0, 0.0, 0.0], 0.5, 1.0, 0.0),
            material_req(0x1, [0.0, 0.0, 4.01, 0.0], 0.5, 1.0, 0.0),
            material_req(0x1, [f32::NAN, 0.0, 0.0, 0.0], 0.5, 1.0, 0.0),
            material_req(0x1, [0.0, f32::INFINITY, 0.0, 0.0], 0.5, 1.0, 0.0),
            material_req(0x1, [0.0; 4], -0.01, 1.0, 0.0),
            material_req(0x1, [0.0; 4], 1.01, 1.0, 0.0),
            material_req(0x1, [0.0; 4], f32::NAN, 1.0, 0.0),
            material_req(0x2, [0.0; 4], 0.0, -0.01, 0.0),
            material_req(0x2, [0.0; 4], 0.0, 4.01, 0.0),
            material_req(0x2, [0.0; 4], 0.0, f32::INFINITY, 0.0),
            material_req(0x4, [0.0; 4], 0.0, 1.0, -1.01),
            material_req(0x4, [0.0; 4], 0.0, 1.0, 1.01),
            material_req(0x4, [0.0; 4], 0.0, 1.0, f32::NEG_INFINITY),
        ];
        for bad in bad_mats {
            assert!(s.dispatch(22, &bad).is_err());
        }
        assert_eq!(s.next, 0);

        // Register real Yattee material; op 7 must reject releasing it and keep it usable.
        let mat_id = u32::from_le_bytes(s.dispatch(22, &yattee)?.try_into().unwrap());
        assert_eq!(mat_id, 1);
        assert!(s.dispatch(7, &mat_id.to_le_bytes()).is_err());
        assert!(s.materials.contains_key(&mat_id));

        // Register a matrix and texture to check cross-handle rejection too.
        let mut ident_mat = [0.0f32; 20];
        ident_mat[0] = 1.0;
        ident_mat[6] = 1.0;
        ident_mat[12] = 1.0;
        ident_mat[18] = 1.0;
        let vib_id = u32::from_le_bytes(s.dispatch(21, &floats(&ident_mat))?.try_into().unwrap());
        let mut tex_req = words(&[80, 2, 2]);
        tex_req.extend_from_slice(&[255u8; 16]);
        let tex_id = u32::from_le_bytes(s.dispatch(10, &tex_req)?.try_into().unwrap());

        // Render Yattee nav-bar material at sigma=0 and sigma=67.5 over opaque solid (0.2, 0.4, 0.8, 1.0).
        let full = [0., 0., 8., 8.];
        let solid = draw_rec(1, 0, full, full, [0.; 4], [0.; 4], [0.2, 0.4, 0.8, 1.0], 1., 0., 0.);
        let mat_s0 = draw_rec(6, 0, full, full, [0.; 4], [0.; 4], [mat_id as f32, 0., 0., 0.], 1., 0., 0.);
        let mat_blur = draw_rec(6, 0, full, full, [0.; 4], [0.; 4], [mat_id as f32, 0., 0., 0.], 1., 0., 67.5);
        let out_s0 = s.dispatch(20, &scene_packet(8, 8, &[solid.clone(), mat_s0]))?;
        let out_blur = s.dispatch(20, &scene_packet(8, 8, &[solid.clone(), mat_blur]))?;
        // Independent fp64 oracle for solid (0.2, 0.4, 0.8, 1.0) through Yattee material.
        let (r, g, b) = (51.0 / 255.0, 102.0 / 255.0, 204.0 / 255.0);
        let x = 0.2125 * r + 0.7154 * g + 0.0721 * b;
        let (v0, v1, v2, v3) = (0.80f64, 0.90, 1.10, 0.825);
        let px = 3.0 * (v1 - v2) + (v3 - v0);
        let py = 3.0 * (v0 - 2.0 * v1 + v2);
        let pz = 3.0 * (v1 - v0);
        let cx = (((px * x + py) * x + pz) * x + v0).clamp(0.0, 1.0);
        let (mr, mg, mb) = (r + 0.75 * (cx - r), g + 0.75 * (cx - g), b + 0.75 * (cx - b));
        let sat = 1.1f64;
        let (lr, lg, lb) = (0.2126, 0.7152, 0.0722);
        let sr = (lr + sat * 0.7873) * mr + (1.0 - sat) * lg * mg + (1.0 - sat) * lb * mb;
        let sg = (1.0 - sat) * lr * mr + (lg + sat * 0.2848) * mg + (1.0 - sat) * lb * mb;
        let sb = (1.0 - sat) * lr * mr + (1.0 - sat) * lg * mg + (lb + sat * 0.9278) * mb;
        let expect_bgra = [
            ((sb + 0.1).clamp(0.0, 1.0) * 255.0).round() as i32,
            ((sg + 0.1).clamp(0.0, 1.0) * 255.0).round() as i32,
            ((sr + 0.1).clamp(0.0, 1.0) * 255.0).round() as i32,
            255,
        ];
        for (label, buf) in [("sigma=0", &out_s0), ("sigma=67.5", &out_blur)] {
            for px in buf.chunks_exact(4) {
                for c in 0..4 {
                    assert!(
                        (i32::from(px[c]) - expect_bgra[c]).abs() <= 1,
                        "{label} channel {c}: got {:?}, expected {:?}",
                        px,
                        expect_bgra
                    );
                }
            }
        }

        // Negative kind 6 controls (validated before offscreen/opacity=0 early skip).
        let bad_kind6 = [
            draw_rec(6, 0, full, full, [0.; 4], [0.; 4], [999., 0., 0., 0.], 1., 0., 0.),
            draw_rec(6, 0, full, full, [0.; 4], [0.; 4], [0., 0., 0., 0.], 1., 0., 0.),
            draw_rec(6, 0, full, full, [0.; 4], [0.; 4], [-1., 0., 0., 0.], 1., 0., 0.),
            draw_rec(6, 0, full, full, [0.; 4], [0.; 4], [1.5, 0., 0., 0.], 1., 0., 0.),
            draw_rec(6, 0, full, full, [0.; 4], [0.; 4], [16_777_218., 0., 0., 0.], 1., 0., 0.),
            draw_rec(6, 0, full, full, [0.; 4], [0.; 4], [f32::NAN, 0., 0., 0.], 1., 0., 0.),
            draw_rec(6, 0, full, full, [0.; 4], [0.; 4], [vib_id as f32, 0., 0., 0.], 1., 0., 0.),
            draw_rec(6, 0, full, full, [0.; 4], [0.; 4], [tex_id as f32, 0., 0., 0.], 1., 0., 0.),
            draw_rec(6, tex_id, full, full, [0.; 4], [0.; 4], [mat_id as f32, 0., 0., 0.], 1., 0., 0.),
            draw_rec(6, 0, full, full, [0.; 4], [0., 0., 1., 1.], [mat_id as f32, 0., 0., 0.], 1., 0., 0.),
            draw_rec(6, 0, full, full, [0.; 4], [0.; 4], [mat_id as f32, 1., 0., 0.], 1., 0., 0.),
            draw_rec(6, 0, full, full, [0.; 4], [0.; 4], [mat_id as f32, 0., 0.1, 0.], 1., 0., 0.),
            draw_rec(6, 0, full, full, [0.; 4], [0.; 4], [mat_id as f32, 0., 0., 0.1], 1., 0., 0.),
            draw_rec(6, 0, full, full, [0.; 4], [0.; 4], [mat_id as f32, 0., 0., 0.], 1., 0., 128.5),
            draw_rec(6, 0, full, full, [0.; 4], [0.; 4], [mat_id as f32, 0., 0., 0.], 1., 0., -0.5),
            draw_rec(6, 0, full, full, [0.; 4], [0.; 4], [mat_id as f32, 0., 0., 0.], 1., 0., f32::NAN),
            // Invalid kind 6 must still fail when opacity=0 or offscreen.
            draw_rec(6, 0, full, full, [0.; 4], [0., 0., 1., 1.], [mat_id as f32, 0., 0., 0.], 0., 0., 0.),
            draw_rec(6, 0, full, [20., 20., 4., 4.], [0.; 4], [0.; 4], [999., 0., 0., 0.], 1., 0., 0.),
            // Material handle must be rejected in kind 5 (vibrant matrix slot).
            draw_rec(5, tex_id, full, full, [0.; 4], [0., 0., 1., 1.], [mat_id as f32, 1., 0., 0.], 1., 0., 0.),
        ];
        for bad in bad_kind6 {
            assert!(s.dispatch(20, &scene_packet(8, 8, &[bad])).is_err());
        }

        // Valid zero-opacity or offscreen kind 6 leaves base untouched.
        let zero_op = draw_rec(6, 0, full, full, [0.; 4], [0.; 4], [mat_id as f32, 0., 0., 0.], 0., 0., 12.0);
        let offscreen = draw_rec(6, 0, full, [20., 20., 4., 4.], [0.; 4], [0.; 4], [mat_id as f32, 0., 0., 0.], 1., 0., 12.0);
        let base = s.dispatch(20, &scene_packet(8, 8, &[solid.clone()]))?;
        assert_eq!(s.dispatch(20, &scene_packet(8, 8, &[solid, zero_op, offscreen]))?, base);

        // Max 64 materials per session; 65th rejected.
        for _ in 1..64 {
            let h = u32::from_le_bytes(s.dispatch(22, &yattee)?.try_into().unwrap());
            assert!((1..=(1 << 24)).contains(&h));
        }
        assert_eq!(s.materials.len(), 64);
        assert!(s.dispatch(22, &yattee).is_err());

        // Handle boundary [1, 2^24]: 2^24 succeeds, 2^24 + 1 rejected.
        let mut cap = test_session()?;
        cap.next = (1 << 24) - 1;
        let max_id = u32::from_le_bytes(cap.dispatch(22, &yattee)?.try_into().unwrap());
        assert_eq!(max_id, 1 << 24);
        assert!(cap.dispatch(22, &yattee).is_err());
        assert_eq!(cap.next, 1 << 24);

        // Materials count against the 1024 session object cap.
        let mut obj_cap = test_session()?;
        for _ in 0..1023 {
            let _ = obj_cap.dispatch(11, &words(&[0, 0, 0, 0]))?;
        }
        let last = u32::from_le_bytes(obj_cap.dispatch(22, &yattee)?.try_into().unwrap());
        assert_eq!(last, 1024);
        assert!(obj_cap.dispatch(22, &yattee).is_err());
        assert!(obj_cap.dispatch(11, &words(&[0, 0, 0, 0])).is_err());
        Ok(())
    }

    #[test]
    fn stage_profiler_records_uploads_and_scene_stages() -> Result<()> {
        let mut s = test_session()?;
        s.stage_profiler = Some(stage_profile::StageProfiler::new_silent());
        let mut tex_req = words(&[80, 4, 4]);
        tex_req.extend([10, 20, 30, 255].repeat(16));
        let t1 = u32::from_le_bytes(s.dispatch(10, &tex_req)?.try_into().unwrap());
        let t2 = u32::from_le_bytes(s.dispatch(10, &tex_req)?.try_into().unwrap());
        let full = [0., 0., 4., 4.];
        let unit = [0., 0., 1., 1.];
        let d1 = draw_rec(2, t1, full, full, [0.; 4], unit, [0.; 4], 1., 0., 0.);
        let d2 = draw_rec(2, t2, full, full, [0.; 4], unit, [0.; 4], 1., 0., 0.);
        let _ = s.dispatch(20, &scene_packet(4, 4, &[d1.clone(), d2]))?;
        // Second frame with zero uploads.
        let _ = s.dispatch(20, &scene_packet(4, 4, &[d1]))?;
        let prof = s.stage_profiler.as_ref().unwrap();
        let samples = prof.samples();
        assert_eq!(samples.len(), 2);
        assert_eq!(samples[0].uploads, 2);
        assert_eq!(samples[1].uploads, 0);
        assert_eq!(samples[1].upload_us, 0);
        assert!(samples[0].total_us >= samples[0].decode_us);
        assert!(samples[0].total_us >= samples[0].submit_us);
        assert_eq!((samples[0].retire_us, samples[0].record_us), (0, 0)); // readback path
        assert!(prof.buffered_text().contains("[iwm-prof] frame=1 uploads=2 "));
        let summary = stage_profile::StageSummary::compute(samples);
        assert_eq!(summary.frames, 2);
        assert_eq!(summary.total_uploads, 2);
        Ok(())
    }

    #[test]
    fn idle_maintenance_polls_gpu_nonblockingly_and_defers_pipeline_flush_until_quiet() -> Result<()>
    {
        use std::time::{Duration, Instant};

        let mut idle = IdleMaintenance::default();
        let t0 = Instant::now();
        let mut polls = 0usize;
        let mut flushes = 0usize;

        // 1. Lone last frame: non-blocking GPU polls back off (8, 8, 16, 32, 64, 64 ms)
        //    and never flush the pipeline cache while GPU slots remain in flight.
        let mut now = t0;
        let expected_gpu_steps = [8u64, 8, 16, 32, 64, 64];
        for (i, &step_ms) in expected_gpu_steps.iter().enumerate() {
            let deadline = idle.plan_deadline(now, true, true).unwrap();
            assert_eq!(deadline, now + Duration::from_millis(step_ms), "step {i}");
            now = deadline;
            let remain_in_flight = i + 1 < expected_gpu_steps.len();
            idle.on_idle_tick(
                now,
                || {
                    polls += 1;
                    Ok(remain_in_flight)
                },
                || {
                    flushes += 1;
                    true
                },
                true,
            )?;
            assert_eq!(flushes, 0, "must not flush pipeline cache while GPU in-flight");
        }
        assert_eq!(polls, expected_gpu_steps.len());

        // 2. Once all GPU slots finish, wait >= 500 ms quiet before non-blocking try_flush.
        //    Contended try_flush retains dirty and retries with bounded backoff (500, 1000 ms).
        let quiet_deadline = idle.plan_deadline(now, false, true).unwrap();
        assert_eq!(quiet_deadline, now + Duration::from_millis(500));
        // Repeated planning before deadline preserves the original quiet anchor.
        assert_eq!(
            idle.plan_deadline(now + Duration::from_millis(100), false, true),
            Some(quiet_deadline)
        );
        now = quiet_deadline;
        idle.on_idle_tick(
            now,
            || panic!("must not poll GPU when 0 slots in flight"),
            || {
                flushes += 1;
                false // contended flock
            },
            true,
        )?;
        assert_eq!(flushes, 1);

        let retry1 = idle.plan_deadline(now, false, true).unwrap();
        assert_eq!(retry1, now + Duration::from_millis(500));
        now = retry1;
        idle.on_idle_tick(
            now,
            || panic!("must not poll GPU"),
            || {
                flushes += 1;
                false // still contended
            },
            true,
        )?;
        assert_eq!(flushes, 2);

        let retry2 = idle.plan_deadline(now, false, true).unwrap();
        assert_eq!(retry2, now + Duration::from_millis(1000));
        now = retry2;
        idle.on_idle_tick(
            now,
            || panic!("must not poll GPU"),
            || {
                flushes += 1;
                true // persisted
            },
            true,
        )?;
        assert_eq!(flushes, 3);
        assert_eq!(idle.plan_deadline(now, false, false), None);

        // 3. Continuously busy 60 Hz peer (16 ms arrivals): idle poll at 8 ms does not
        //    trigger pipeline cache flush even across > 1 s of continuous frames.
        let mut busy_flushes = 0usize;
        let mut busy_polls = 0usize;
        for frame in 0..80u64 {
            let start = t0 + Duration::from_millis(frame * 16);
            idle.note_activity();
            let d = idle.plan_deadline(start, true, true).unwrap();
            assert_eq!(d, start + Duration::from_millis(8));
            idle.on_idle_tick(
                d,
                || {
                    busy_polls += 1;
                    Ok(true) // GPU finishes at 12 ms > 8 ms
                },
                || {
                    busy_flushes += 1;
                    true
                },
                true,
            )?;
            // Next frame arrives at +16 ms, before any quiet flush can ever arm.
        }
        assert_eq!(busy_polls, 80);
        assert_eq!(busy_flushes, 0);

        // 4. Dirty pipeline cache with 0 in-flight GPU slots still flushes after 500 ms quiet.
        idle.note_activity();
        let d = idle.plan_deadline(t0, false, true).unwrap();
        assert_eq!(d, t0 + Duration::from_millis(500));
        let mut quiet_flushed = false;
        idle.on_idle_tick(
            d,
            || panic!("no GPU slot in flight"),
            || {
                quiet_flushed = true;
                true
            },
            true,
        )?;
        assert!(quiet_flushed);
        Ok(())
    }

    #[cfg(target_os = "linux")]
    #[test]
    fn wait_stream_until_wakes_immediately_on_guest_and_expires_when_idle() -> Result<()> {
        use std::time::{Duration, Instant};
        let (guest, mut client) = UnixStream::pair()?;

        let t0 = Instant::now();
        assert!(!wait_stream_until(&guest, t0 + Duration::from_millis(15))?);
        assert!(t0.elapsed() >= Duration::from_millis(10));

        let waker = std::thread::spawn(move || {
            std::thread::sleep(Duration::from_millis(15));
            client.write_all(b"p").unwrap();
        });
        let start = Instant::now();
        assert!(wait_stream_until(&guest, start + Duration::from_millis(500))?);
        let elapsed = start.elapsed();
        waker.join().unwrap();
        assert!(
            elapsed < Duration::from_millis(250),
            "guest waited behind quiet timeout: {elapsed:?}"
        );
        Ok(())
    }
}
