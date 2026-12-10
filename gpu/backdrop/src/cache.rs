// SPDX-License-Identifier: MIT
//! Static backdrop ROI cache: avoids redundant downsample/blur compute dispatches and
//! TBDR GMEM store/load flushes when pixels behind a backdrop's ±3σ halo are unchanged.
use crate::scene::{intersects, Paint, Pipelines, Quad};
use crate::vkutil::Objects;
use crate::{Error, Plan, Result};
use ash::vk;

/// Maximum number of cached blurred ROI slots owned by a `Painter`.
pub const MAX_ROI_SLOTS: usize = 6;
/// Maximum total RGBA8 VRAM budget across all cached ROI slots (4 MiB).
pub const MAX_ROI_BYTES: u64 = 4 * 1024 * 1024;
/// Minimum frame distance before a cached slot may be recycled or evicted.
/// With 3 AHB scanout slots (2 in-flight credits), waiting until
/// `current_frame - last_used_frame > 3` guarantees all reading fences have retired.
pub const MAX_IN_FLIGHT_FRAMES: u64 = 3;

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct BackdropCacheStats {
    pub hits: u64,
    pub misses: u64,
    pub uncached_fallbacks: u64,
    pub evictions: u64,
    pub active_slots: usize,
    pub used_bytes: u64,
}

/// Deterministic, dependency-free SipHash-2-4 with 128-bit output (per Aumasson & Bernstein).
struct SipHash128 {
    v0: u64,
    v1: u64,
    v2: u64,
    v3: u64,
    buf: u64,
    buf_len: usize,
    total_len: usize,
}

impl SipHash128 {
    fn new() -> Self {
        // Fixed domain-separation key ("ioswine-backdrop").
        const K0: u64 = 0x696f_7377_696e_652d;
        const K1: u64 = 0x6261_636b_6472_6f70;
        Self {
            v0: K0 ^ 0x736f_6d65_7073_6575,
            v1: K1 ^ 0x646f_7261_6e64_6f6d ^ 0xee,
            v2: K0 ^ 0x6c79_6765_6e65_7261,
            v3: K1 ^ 0x7465_6462_7974_6573,
            buf: 0,
            buf_len: 0,
            total_len: 0,
        }
    }

    #[inline]
    fn sipround(&mut self) {
        self.v0 = self.v0.wrapping_add(self.v1);
        self.v1 = self.v1.rotate_left(13);
        self.v1 ^= self.v0;
        self.v0 = self.v0.rotate_left(32);
        self.v2 = self.v2.wrapping_add(self.v3);
        self.v3 = self.v3.rotate_left(16);
        self.v3 ^= self.v2;
        self.v0 = self.v0.wrapping_add(self.v3);
        self.v3 = self.v3.rotate_left(21);
        self.v3 ^= self.v0;
        self.v2 = self.v2.wrapping_add(self.v1);
        self.v1 = self.v1.rotate_left(17);
        self.v1 ^= self.v2;
        self.v2 = self.v2.rotate_left(32);
    }

    fn write(&mut self, bytes: &[u8]) {
        self.total_len = self.total_len.wrapping_add(bytes.len());
        for &b in bytes {
            self.buf |= u64::from(b) << (self.buf_len * 8);
            self.buf_len += 1;
            if self.buf_len == 8 {
                let m = self.buf;
                self.v3 ^= m;
                self.sipround();
                self.sipround();
                self.v0 ^= m;
                self.buf = 0;
                self.buf_len = 0;
            }
        }
    }

    #[inline]
    fn u8(&mut self, v: u8) {
        self.write(&[v]);
    }
    #[inline]
    fn i32(&mut self, v: i32) {
        self.write(&v.to_le_bytes());
    }
    #[inline]
    fn u32(&mut self, v: u32) {
        self.write(&v.to_le_bytes());
    }
    #[inline]
    fn u64(&mut self, v: u64) {
        self.write(&v.to_le_bytes());
    }
    #[inline]
    fn u128(&mut self, v: u128) {
        self.write(&v.to_le_bytes());
    }
    #[inline]
    fn f32(&mut self, v: f32) {
        // Canonicalize -0.0 to +0.0 so equivalent floats produce identical keys.
        let bits = if v == 0.0 { 0u32 } else { v.to_bits() };
        self.u32(bits);
    }
    #[inline]
    fn rect(&mut self, r: vk::Rect2D) {
        self.i32(r.offset.x);
        self.i32(r.offset.y);
        self.u32(r.extent.width);
        self.u32(r.extent.height);
    }
    #[inline]
    fn quad(&mut self, q: &Quad) {
        for v in q.dst {
            self.f32(v);
        }
        for v in q.mask {
            self.f32(v);
        }
        for v in q.uv {
            self.f32(v);
        }
        for v in q.rgba {
            self.f32(v);
        }
        self.f32(q.opacity);
        self.f32(q.radius);
    }

    fn finish(mut self) -> u128 {
        let b = self.buf | ((self.total_len as u64 & 0xff) << 56);
        self.v3 ^= b;
        self.sipround();
        self.sipround();
        self.v0 ^= b;

        self.v2 ^= 0xee;
        for _ in 0..4 {
            self.sipround();
        }
        let lo = self.v0 ^ self.v1 ^ self.v2 ^ self.v3;

        self.v1 ^= 0xdd;
        for _ in 0..4 {
            self.sipround();
        }
        let hi = self.v0 ^ self.v1 ^ self.v2 ^ self.v3;

        u128::from(lo) | (u128::from(hi) << 64)
    }
}

/// Compute a deterministic 128-bit cache key for `Paint::Backdrop(plan)` at index `index`
/// in `paint`. Covers all pre-blur plan parameters plus every ordered preceding draw in
/// `paint[0..index]` whose screen bounding box intersects `plan.source_rect()` (which
/// already includes the full ±3σ Gaussian source halo).
///
/// Post-blur composite parameters (`bounds`, `clip`, `corner_radius`, `tint`, `opacity`,
/// `saturation`) are applied in `material.frag` / `draw_cached_inline`, so they are excluded
/// for the target backdrop (enabling 100% cache hits during fade/morph animations over static
/// content) and included for any *underlying* `Paint::Backdrop` whose composited pixels enter
/// this backdrop's halo.
pub(crate) fn compute_backdrop_key<F>(
    paint: &[Paint],
    index: usize,
    plan: &Plan,
    prev_backdrop_keys: &[(usize, u128)],
    tex_gen: F,
) -> u128
where
    F: Fn(u32) -> u64,
{
    let mut h = SipHash128::new();
    let halo = plan.source_rect();

    // 1. Pre-blur plan identity (canvas, source halo, work/final rects, step, kernel, pre_material).
    h.u8(0);
    h.u32(plan.canvas.width);
    h.u32(plan.canvas.height);
    h.f32(plan.layer.sigma);
    match plan.pre_material {
        None => h.u8(0),
        Some(m) => {
            h.u8(1);
            h.u32(m.flags);
            for v in m.luma_coeff {
                h.f32(v);
            }
            h.f32(m.luma_amount);
            h.f32(m.saturation);
            h.f32(m.brightness);
        }
    }
    h.rect(halo);
    let work = plan.work_extent();
    h.u32(work.width);
    h.u32(work.height);
    h.rect(plan.final_sample_rect());
    h.i32(plan.step);
    h.i32(plan.kernel.count);
    h.f32(plan.kernel.center);
    for i in 0..plan.kernel.count as usize {
        h.f32(plan.kernel.taps[i][0]);
        h.f32(plan.kernel.taps[i][1]);
    }

    // 2. Ordered preceding draws intersecting `halo` (full ±3σ source rect).
    // Track clip-group stack so EndClip is hashed iff its matching BeginClip intersected `halo`.
    let mut clip_stack = [false; 4];
    let mut clip_depth = 0usize;

    for (j, prev) in paint[..index].iter().enumerate() {
        match prev {
            Paint::Solid(area, quad) => {
                if intersects(*area, halo) {
                    h.u8(1);
                    h.rect(*area);
                    h.quad(quad);
                }
            }
            Paint::Image(area, quad, id, _) => {
                if intersects(*area, halo) {
                    h.u8(2);
                    h.rect(*area);
                    h.quad(quad);
                    h.u32(*id);
                    h.u64(tex_gen(*id));
                }
            }
            Paint::Backdrop(prev_plan) => {
                if intersects(prev_plan.draw_rect(), halo) {
                    h.u8(3);
                    if let Some(&(_, prev_key)) = prev_backdrop_keys.iter().find(|&&(k, _)| k == j) {
                        h.u128(prev_key);
                    } else {
                        // Defensive fallback if not pre-populated.
                        h.rect(prev_plan.draw_rect());
                        h.f32(prev_plan.layer.sigma);
                    }
                    // An underlying backdrop's composited pixels depend on its post-blur material.
                    for v in prev_plan.layer.bounds {
                        h.f32(v);
                    }
                    h.rect(prev_plan.layer.clip);
                    h.f32(prev_plan.layer.corner_radius);
                    for v in prev_plan.layer.tint {
                        h.f32(v);
                    }
                    h.f32(prev_plan.layer.opacity);
                    h.f32(prev_plan.saturation);
                }
            }
            Paint::VibrantMask(area, quad, id, _, matrix) => {
                if intersects(*area, halo) {
                    h.u8(4);
                    h.rect(*area);
                    h.quad(quad);
                    h.u32(*id);
                    h.u64(tex_gen(*id));
                    for &v in matrix {
                        h.f32(v);
                    }
                }
            }
            Paint::BeginClip(area, quad, id, _) => {
                let hit = intersects(*area, halo);
                if clip_depth < clip_stack.len() {
                    clip_stack[clip_depth] = hit;
                }
                clip_depth += 1;
                if hit {
                    h.u8(5);
                    h.u32(clip_depth as u32);
                    h.rect(*area);
                    h.quad(quad);
                    h.u32(*id);
                    h.u64(tex_gen(*id));
                }
            }
            Paint::EndClip => {
                if clip_depth > 0 {
                    clip_depth -= 1;
                    let hit = clip_depth < clip_stack.len() && clip_stack[clip_depth];
                    if hit {
                        h.u8(6);
                        h.u32((clip_depth + 1) as u32);
                    }
                }
            }
        }
    }

    h.finish()
}

pub(crate) fn roi_extent_and_bytes(work_extent: vk::Extent2D) -> (vk::Extent2D, u64) {
    let extent = vk::Extent2D {
        width: work_extent.width.max(1).next_power_of_two(),
        height: work_extent.height.max(1).next_power_of_two(),
    };
    let bytes = u64::from(extent.width) * u64::from(extent.height) * 4;
    (extent, bytes)
}

pub(crate) enum CacheLookup {
    Hit {
        read_set: vk::DescriptorSet,
    },
    MissPopulate {
        image: vk::Image,
        read_set: vk::DescriptorSet,
    },
    MissUncached,
}

struct CachedSlot<T> {
    /// Committed cache key, or `None` if invalidated/rolled back (storage retained until retired).
    key: Option<u128>,
    /// Uncommitted key populated during the current `Canvas::record` before `commit_pending`.
    pending_key: Option<u128>,
    /// Frame in which this slot was last populated (for post-submit rollback).
    populated_frame: u64,
    /// Previous `last_used_frame` before staging `pending_key` (0 for brand-new unsubmitted slot).
    prev_last_used_frame: u64,
    extent: vk::Extent2D,
    bytes: u64,
    last_used_frame: u64,
    payload: T,
}

struct SharedDescriptorPool {
    pool: Option<vk::DescriptorPool>,
    free_sets: Vec<vk::DescriptorSet>,
    _objects: Option<Objects>,
}

impl SharedDescriptorPool {
    fn new() -> Self {
        Self {
            pool: None,
            free_sets: Vec::with_capacity(MAX_ROI_SLOTS),
            _objects: None,
        }
    }

    unsafe fn acquire(&mut self, r: &Pipelines) -> Result<vk::DescriptorSet> {
        if let Some(set) = self.free_sets.pop() {
            return Ok(set);
        }
        let d = &r.device;
        let pool = match self.pool {
            Some(pool) => pool,
            None => {
                let mut o = Objects::new(d);
                let pool = d.create_descriptor_pool(
                    &vk::DescriptorPoolCreateInfo::default()
                        .max_sets(MAX_ROI_SLOTS as u32)
                        .pool_sizes(&[vk::DescriptorPoolSize {
                            ty: crate::SAMPLE,
                            descriptor_count: MAX_ROI_SLOTS as u32,
                        }]),
                    None,
                )?;
                o.own(move |d| d.destroy_descriptor_pool(pool, None));
                self.pool = Some(pool);
                self._objects = Some(o);
                pool
            }
        };
        let set = d.allocate_descriptor_sets(
            &vk::DescriptorSetAllocateInfo::default()
                .descriptor_pool(pool)
                .set_layouts(&[r.blur.final_set_layout()]),
        )?[0];
        Ok(set)
    }

    fn release(&mut self, set: vk::DescriptorSet) {
        self.free_sets.push(set);
    }
}

pub(crate) struct GpuSlot {
    image: vk::Image,
    read_set: vk::DescriptorSet,
    _objects: Objects,
}

impl GpuSlot {
    unsafe fn new(
        r: &Pipelines,
        pool: &mut SharedDescriptorPool,
        extent: vk::Extent2D,
    ) -> Result<Self> {
        let d = &r.device;
        let mut o = Objects::new(d);
        let (image, view) = o.image(
            &r.memory,
            extent,
            crate::SCRATCH,
            vk::ImageUsageFlags::TRANSFER_DST | vk::ImageUsageFlags::SAMPLED,
        )?;
        let read_set = pool.acquire(r)?;
        let info = [vk::DescriptorImageInfo::default()
            .sampler(r.blur.sampler())
            .image_view(view)
            .image_layout(crate::READ)];
        d.update_descriptor_sets(
            &[vk::WriteDescriptorSet::default()
                .dst_set(read_set)
                .dst_binding(0)
                .descriptor_type(crate::SAMPLE)
                .image_info(&info)],
            &[],
        );
        Ok(Self {
            image,
            read_set,
            _objects: o,
        })
    }
}

/// Generic cache state machine (parameterized over `T` so unit tests can exercise
/// eviction, in-flight fence safety, scroll-thrash admission filtering, pending-entry
/// rollback, and budget enforcement without a Vulkan device).
pub(crate) struct RoiCache<T> {
    frame_index: u64,
    slots: Vec<CachedSlot<T>>,
    /// Keys missed on the immediately preceding frame (fixed stack ring, zero heap alloc).
    prev_miss_keys: [u128; 16],
    prev_miss_len: usize,
    curr_miss_keys: [u128; 16],
    curr_miss_len: usize,
    /// Number of novel (non-repeating) misses recorded in the current frame.
    frame_novel_misses: u32,
    /// Consecutive frames with >=1 novel cache miss (detects active scroll even when
    /// another stationary backdrop ROI continues hitting every frame).
    scroll_miss_streak: u32,
    used_bytes: u64,
    hits: u64,
    misses: u64,
    uncached_fallbacks: u64,
    evictions: u64,
}

impl<T> Default for RoiCache<T> {
    fn default() -> Self {
        Self::new()
    }
}

impl<T> RoiCache<T> {
    pub(crate) fn new() -> Self {
        Self {
            frame_index: 0,
            slots: Vec::with_capacity(MAX_ROI_SLOTS),
            prev_miss_keys: [0; 16],
            prev_miss_len: 0,
            curr_miss_keys: [0; 16],
            curr_miss_len: 0,
            frame_novel_misses: 0,
            scroll_miss_streak: 0,
            used_bytes: 0,
            hits: 0,
            misses: 0,
            uncached_fallbacks: 0,
            evictions: 0,
        }
    }

    pub(crate) fn begin_frame(&mut self) -> u64 {
        // Defensive: any uncommitted entry left over from an abandoned/failed frame
        // must never survive as live into the next frame.
        self.discard_pending();
        if self.frame_index > 0 {
            if self.frame_novel_misses > 0 {
                self.scroll_miss_streak = self.scroll_miss_streak.saturating_add(1);
            } else {
                self.scroll_miss_streak = 0;
            }
            self.prev_miss_keys = self.curr_miss_keys;
            self.prev_miss_len = self.curr_miss_len;
            self.curr_miss_len = 0;
            self.frame_novel_misses = 0;
        }
        self.frame_index = self.frame_index.saturating_add(1);
        self.frame_index
    }

    /// Publish all slots staged during the current frame after command-buffer recording
    /// succeeds.
    pub(crate) fn commit_pending(&mut self) {
        for s in &mut self.slots {
            if let Some(key) = s.pending_key.take() {
                s.key = Some(key);
                s.prev_last_used_frame = s.last_used_frame;
            }
        }
    }

    /// Roll back all uncommitted slots staged during the current failed `Canvas::record`.
    /// Keeps underlying GPU allocations alive until old fences retire while ensuring no
    /// later frame can hit an uninitialized or stale blur image.
    pub(crate) fn discard_pending(&mut self) {
        for s in &mut self.slots {
            if s.pending_key.take().is_some() {
                s.key = None;
                s.populated_frame = 0;
                s.last_used_frame = s.prev_last_used_frame;
            }
        }
    }

    /// Invalidate any slot staged or populated in the most recent frame (e.g. if queue
    /// submission fails after `Canvas::record` returned `Ok`). Retains GPU storage with
    /// conservative fence age until `MAX_IN_FLIGHT_FRAMES` retire.
    pub(crate) fn discard_last_frame(&mut self) {
        let current = self.frame_index;
        for s in &mut self.slots {
            if s.pending_key.take().is_some() || (current > 0 && s.populated_frame == current) {
                s.key = None;
                s.populated_frame = 0;
                s.last_used_frame = current;
                s.prev_last_used_frame = current;
            }
        }
    }

    pub(crate) fn stats(&self) -> BackdropCacheStats {
        BackdropCacheStats {
            hits: self.hits,
            misses: self.misses,
            uncached_fallbacks: self.uncached_fallbacks,
            evictions: self.evictions,
            active_slots: self
                .slots
                .iter()
                .filter(|s| s.key.is_some() || s.pending_key.is_some())
                .count(),
            used_bytes: self.used_bytes,
        }
    }

    fn is_evictable(current_frame: u64, last_used_frame: u64) -> bool {
        last_used_frame == 0 || current_frame.saturating_sub(last_used_frame) > MAX_IN_FLIGHT_FRAMES
    }

    /// Look up `key` or stage a pending slot for `work_extent`, respecting `MAX_ROI_SLOTS`,
    /// `MAX_ROI_BYTES`, `MAX_IN_FLIGHT_FRAMES` fence safety, and the 2-frame scroll-thrash
    /// stability admission filter. Newly populated slots remain pending until
    /// `commit_pending()` is called.
    fn lookup_or_acquire<C, F, E>(
        &mut self,
        ctx: &mut C,
        key: u128,
        work_extent: vk::Extent2D,
        alloc: F,
        mut on_evict: E,
    ) -> Result<Option<(bool, &T)>>
    where
        F: FnOnce(&mut C, vk::Extent2D) -> Result<T>,
        E: FnMut(&mut C, T),
    {
        let current = self.frame_index;

        // 1. Check for cache HIT (committed from an earlier frame, or already staged
        // earlier in this same command buffer). Do NOT reset `scroll_miss_streak` on a
        // hit so one hot stationary blur ROI cannot defeat scroll-thrash protection for
        // a second scrolling blur ROI in the same scene.
        if let Some(pos) = self
            .slots
            .iter()
            .position(|s| s.key == Some(key) || s.pending_key == Some(key))
        {
            self.slots[pos].last_used_frame = current;
            self.hits += 1;
            return Ok(Some((true, &self.slots[pos].payload)));
        }

        // 2. Cache MISS.
        self.misses += 1;
        let repeated = self.prev_miss_keys[..self.prev_miss_len].contains(&key);
        if !repeated {
            self.frame_novel_misses = self.frame_novel_misses.saturating_add(1);
        }
        if self.curr_miss_len < self.curr_miss_keys.len()
            && !self.curr_miss_keys[..self.curr_miss_len].contains(&key)
        {
            self.curr_miss_keys[self.curr_miss_len] = key;
            self.curr_miss_len += 1;
        }
        // 2-frame scroll-thrash stability admission filter: during active scroll (2+
        // consecutive frames with novel misses, even alongside stationary cache hits),
        // bypass caching for novel keys so we avoid mid-scroll vkAllocateMemory,
        // vkCmdCopyImage, and eviction thrash. Once scroll stops and a key repeats on
        // the next frame, admit it immediately.
        if !repeated && self.scroll_miss_streak >= 2 {
            self.uncached_fallbacks += 1;
            return Ok(None);
        }

        let (req_extent, req_bytes) = roi_extent_and_bytes(work_extent);
        if req_bytes > MAX_ROI_BYTES {
            self.uncached_fallbacks += 1;
            return Ok(None);
        }

        // 3. Fast path: reuse an evictable (retired or rolled-back) slot with exact
        // matching extent (zero alloc), preferring already-empty slots first.
        if let Some(pos) = self
            .slots
            .iter()
            .enumerate()
            .filter(|(_, s)| {
                s.pending_key.is_none()
                    && s.extent == req_extent
                    && Self::is_evictable(current, s.last_used_frame)
            })
            .min_by_key(|(_, s)| (s.key.is_some(), s.last_used_frame))
            .map(|(idx, _)| idx)
        {
            let had_key = self.slots[pos].key.is_some();
            self.slots[pos].prev_last_used_frame = self.slots[pos].last_used_frame;
            self.slots[pos].key = None;
            self.slots[pos].pending_key = Some(key);
            self.slots[pos].populated_frame = current;
            self.slots[pos].last_used_frame = current;
            if had_key {
                self.evictions += 1;
            }
            return Ok(Some((false, &self.slots[pos].payload)));
        }

        // 4. Check if we can fit a new slot (either directly or by evicting retired LRU slots).
        let need_slot = self.slots.len() >= MAX_ROI_SLOTS;
        let need_bytes = self.used_bytes.saturating_add(req_bytes) > MAX_ROI_BYTES;

        if need_slot || need_bytes {
            // Verify enough retired slots/bytes exist BEFORE evicting anything.
            let mut evictable: Vec<(usize, bool, u64, u64)> = self
                .slots
                .iter()
                .enumerate()
                .filter(|(_, s)| {
                    s.pending_key.is_none() && Self::is_evictable(current, s.last_used_frame)
                })
                .map(|(idx, s)| (idx, s.key.is_some(), s.last_used_frame, s.bytes))
                .collect();
            if evictable.is_empty() {
                self.uncached_fallbacks += 1;
                return Ok(None);
            }
            let max_reclaim: u64 = evictable.iter().map(|(_, _, _, b)| *b).sum();
            if self
                .used_bytes
                .saturating_sub(max_reclaim)
                .saturating_add(req_bytes)
                > MAX_ROI_BYTES
            {
                self.uncached_fallbacks += 1;
                return Ok(None);
            }

            // Evict empty rolled-back slots first, then least-recently-used retired slots,
            // until both slot count and byte budget fit.
            evictable.sort_by_key(|&(_, has_key, last_used, _)| (has_key, last_used));
            let mut to_remove = Vec::new();
            let mut projected_slots = self.slots.len();
            let mut projected_bytes = self.used_bytes;
            for (idx, _, _, bytes) in evictable {
                if projected_slots < MAX_ROI_SLOTS
                    && projected_bytes.saturating_add(req_bytes) <= MAX_ROI_BYTES
                {
                    break;
                }
                to_remove.push(idx);
                projected_slots -= 1;
                projected_bytes = projected_bytes.saturating_sub(bytes);
            }
            // Remove in descending index order so indices stay valid.
            to_remove.sort_unstable_by(|a, b| b.cmp(a));
            for idx in to_remove {
                let removed = self.slots.swap_remove(idx);
                self.used_bytes = self.used_bytes.saturating_sub(removed.bytes);
                if removed.key.is_some() {
                    self.evictions += 1;
                }
                on_evict(ctx, removed.payload);
            }
        }

        // 5. Allocate the new slot. On device OOM, degrade gracefully to uncached blur.
        let payload = match alloc(ctx, req_extent) {
            Ok(p) => p,
            Err(Error::Vulkan(
                vk::Result::ERROR_OUT_OF_DEVICE_MEMORY | vk::Result::ERROR_OUT_OF_HOST_MEMORY,
            )) => {
                self.uncached_fallbacks += 1;
                return Ok(None);
            }
            Err(e) => return Err(e),
        };
        self.used_bytes = self.used_bytes.saturating_add(req_bytes);
        self.slots.push(CachedSlot {
            key: None,
            pending_key: Some(key),
            populated_frame: current,
            prev_last_used_frame: 0,
            extent: req_extent,
            bytes: req_bytes,
            last_used_frame: current,
            payload,
        });
        let last = self.slots.len() - 1;
        Ok(Some((false, &self.slots[last].payload)))
    }
}

pub(crate) struct BackdropRoiCache {
    // Slots drop before the shared descriptor pool.
    cache: RoiCache<GpuSlot>,
    pool: SharedDescriptorPool,
}

impl BackdropRoiCache {
    pub(crate) fn new() -> Self {
        Self {
            cache: RoiCache::new(),
            pool: SharedDescriptorPool::new(),
        }
    }

    pub(crate) fn begin_frame(&mut self) -> u64 {
        self.cache.begin_frame()
    }

    pub(crate) fn commit_pending(&mut self) {
        self.cache.commit_pending();
    }

    pub(crate) fn discard_pending(&mut self) {
        self.cache.discard_pending();
    }

    pub(crate) fn discard_last_frame(&mut self) {
        self.cache.discard_last_frame();
    }

    pub(crate) fn stats(&self) -> BackdropCacheStats {
        self.cache.stats()
    }

    pub(crate) unsafe fn lookup_or_allocate(
        &mut self,
        r: &Pipelines,
        key: u128,
        work_extent: vk::Extent2D,
    ) -> Result<CacheLookup> {
        match self.cache.lookup_or_acquire(
            &mut self.pool,
            key,
            work_extent,
            |pool, extent| GpuSlot::new(r, pool, extent),
            |pool, evicted| pool.release(evicted.read_set),
        )? {
            Some((true, slot)) => Ok(CacheLookup::Hit {
                read_set: slot.read_set,
            }),
            Some((false, slot)) => Ok(CacheLookup::MissPopulate {
                image: slot.image,
                read_set: slot.read_set,
            }),
            None => Ok(CacheLookup::MissUncached),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::{Layer, Plan};

    fn make_quad(x: f32, y: f32, w: f32, h: f32, rgba: [f32; 4]) -> (vk::Rect2D, Quad) {
        let area = vk::Rect2D {
            offset: vk::Offset2D {
                x: x as i32,
                y: y as i32,
            },
            extent: vk::Extent2D {
                width: w as u32,
                height: h as u32,
            },
        };
        let quad = Quad {
            dst: [x, y, w, h],
            mask: [0.; 4],
            uv: [0.; 4],
            rgba,
            opacity: 1.,
            radius: 0.,
        };
        (area, quad)
    }

    fn make_plan(canvas: vk::Extent2D, bounds: [f32; 4], sigma: f32) -> Plan {
        Plan::new(
            canvas,
            Layer {
                bounds,
                clip: vk::Rect2D::default().extent(canvas),
                sigma,
                corner_radius: 0.,
                tint: [0.; 4],
                opacity: 1.,
            },
        )
        .unwrap()
        .unwrap()
    }

    #[test]
    fn key_ignores_draws_outside_halo_and_invalidates_inside_halo() {
        let canvas = vk::Extent2D {
            width: 400,
            height: 400,
        };
        // Bar at y=[0..60], sigma=8 -> step=4, radius=6, halo=(6+1)*4=28 -> source_rect y=[0..88].
        let plan = make_plan(canvas, [0., 0., 400., 60.], 8.0);
        let halo = plan.source_rect();
        assert!(halo.offset.y == 0 && halo.extent.height <= 92);

        let (bg_area, bg_quad) = make_quad(0., 0., 400., 400., [0.2, 0.3, 0.4, 1.]);
        let (out_a, out_q1) = make_quad(10., 250., 50., 50., [1., 0., 0., 1.]);
        let (out_a2, out_q2) = make_quad(200., 300., 80., 80., [0., 1., 0., 1.]);
        let (in_a, in_q) = make_quad(50., 70., 20., 10., [1., 1., 0., 1.]); // inside ±3σ halo, outside draw rect!

        let empty: &[(usize, u128)] = &[];
        let paint_base = vec![
            Paint::Solid(bg_area, bg_quad),
            Paint::Solid(out_a, out_q1),
            Paint::Backdrop(make_plan(canvas, [0., 0., 400., 60.], 8.0)),
        ];
        let paint_outside_moved = vec![
            Paint::Solid(bg_area, bg_quad),
            Paint::Solid(out_a2, out_q2),
            Paint::Backdrop(make_plan(canvas, [0., 0., 400., 60.], 8.0)),
        ];
        let paint_inside_halo = vec![
            Paint::Solid(bg_area, bg_quad),
            Paint::Solid(in_a, in_q),
            Paint::Backdrop(make_plan(canvas, [0., 0., 400., 60.], 8.0)),
        ];

        let k_base = compute_backdrop_key(&paint_base, 2, &plan, empty, |id| u64::from(id));
        let k_out = compute_backdrop_key(&paint_outside_moved, 2, &plan, empty, |id| u64::from(id));
        let k_in = compute_backdrop_key(&paint_inside_halo, 2, &plan, empty, |id| u64::from(id));

        assert_eq!(k_base, k_out, "draw outside ±3σ halo must not change key");
        assert_ne!(k_base, k_in, "draw inside ±3σ halo must invalidate key");
    }

    #[test]
    fn post_blur_material_excluded_for_target_but_included_for_nested_backdrop() {
        let canvas = vk::Extent2D {
            width: 400,
            height: 400,
        };
        let (bg_area, bg_quad) = make_quad(0., 0., 400., 400., [0.2, 0.3, 0.4, 1.]);
        let make_custom = |tint: [f32; 4], opacity: f32, radius: f32, sat: f32| {
            Plan::with_saturation(
                canvas,
                Layer {
                    bounds: [0., 0., 400., 80.],
                    clip: vk::Rect2D::default().extent(canvas),
                    sigma: 8.0,
                    corner_radius: radius,
                    tint,
                    opacity,
                },
                sat,
            )
            .unwrap()
            .unwrap()
        };
        let p_a1 = make_custom([0.1, 0.1, 0.1, 0.3], 0.5, 0.0, 1.0);
        let p_a2 = make_custom([0.6, 0.2, 0.4, 0.7], 0.9, 16.0, 1.8);
        let p_b = make_plan(canvas, [0., 0., 400., 60.], 8.0);

        let paint1 = vec![
            Paint::Solid(bg_area, bg_quad),
            Paint::Backdrop(make_custom([0.1, 0.1, 0.1, 0.3], 0.5, 0.0, 1.0)),
            Paint::Backdrop(make_plan(canvas, [0., 0., 400., 60.], 8.0)),
        ];
        let paint2 = vec![
            Paint::Solid(bg_area, bg_quad),
            Paint::Backdrop(make_custom([0.6, 0.2, 0.4, 0.7], 0.9, 16.0, 1.8)),
            Paint::Backdrop(make_plan(canvas, [0., 0., 400., 60.], 8.0)),
        ];

        let k_a1 = compute_backdrop_key(&paint1, 1, &p_a1, &[], |_| 0);
        let k_a2 = compute_backdrop_key(&paint2, 1, &p_a2, &[], |_| 0);
        assert_eq!(
            k_a1, k_a2,
            "post-blur tint/opacity/radius/saturation must not invalidate target backdrop key"
        );

        let k_b1 = compute_backdrop_key(&paint1, 2, &p_b, &[(1, k_a1)], |_| 0);
        let k_b2 = compute_backdrop_key(&paint2, 2, &p_b, &[(1, k_a2)], |_| 0);
        assert_ne!(
            k_b1, k_b2,
            "changing underlying backdrop's post-blur material must invalidate upper nested backdrop"
        );
    }

    #[test]
    fn in_flight_fence_safety_prevents_recycling_recent_slots() {
        let mut cache: RoiCache<u32> = RoiCache::new();
        let ext = vk::Extent2D {
            width: 64,
            height: 32,
        };
        let mut next_id = 0u32;

        // Frame 1: populate all 6 slots with distinct keys and commit.
        cache.begin_frame();
        for k in 1..=MAX_ROI_SLOTS as u128 {
            let res = cache
                .lookup_or_acquire(
                    &mut next_id,
                    k,
                    ext,
                    |id, _| {
                        *id += 1;
                        Ok(*id)
                    },
                    |_, _| {},
                )
                .unwrap();
            assert!(matches!(res, Some((false, _))));
        }
        cache.commit_pending();
        assert_eq!(cache.stats().active_slots, MAX_ROI_SLOTS);
        assert_eq!(cache.stats().misses, 6);
        assert_eq!(cache.stats().uncached_fallbacks, 0);

        // Frames 2, 3, 4: current_frame - 1 is 1, 2, 3 (<= MAX_IN_FLIGHT_FRAMES=3).
        // A 7th distinct key (even if repeated across frames!) MUST fall back to uncached
        // rather than evicting any in-flight slot!
        for frame in 2..=4u64 {
            assert_eq!(cache.begin_frame(), frame);
            let res = cache
                .lookup_or_acquire(
                    &mut (),
                    999,
                    ext,
                    |_, _| {
                        panic!("must not allocate/evict while all 6 slots are in flight");
                    },
                    |_, _| {},
                )
                .unwrap();
            assert!(res.is_none(), "frame {frame} must fall back to uncached");
            cache.commit_pending();
        }
        assert_eq!(cache.stats().uncached_fallbacks, 3);
        assert_eq!(cache.stats().evictions, 0);

        // Frame 5: current_frame - 1 = 4 > 3 -> slots from frame 1 are now retired and reusable!
        assert_eq!(cache.begin_frame(), 5);
        let res = cache
            .lookup_or_acquire(
                &mut (),
                999,
                ext,
                |_, _| {
                    panic!("exact-extent retired slot should be reused without allocating");
                },
                |_, _| {},
            )
            .unwrap();
        assert!(matches!(res, Some((false, _))));
        cache.commit_pending();
        assert_eq!(cache.stats().evictions, 1);
        assert_eq!(cache.stats().active_slots, MAX_ROI_SLOTS);
    }

    #[test]
    fn scroll_thrash_guard_bypasses_on_consecutive_misses() {
        let mut cache: RoiCache<u32> = RoiCache::new();
        let ext = vk::Extent2D {
            width: 64,
            height: 32,
        };
        let mut allocs = 0u32;

        // Frames 1..=10: continuous scroll with a brand-new key on every frame.
        for k in 1..=10u128 {
            cache.begin_frame();
            let _ = cache
                .lookup_or_acquire(
                    &mut allocs,
                    k,
                    ext,
                    |n, _| {
                        *n += 1;
                        Ok(*n)
                    },
                    |_, _| {},
                )
                .unwrap();
            cache.commit_pending();
        }
        let s = cache.stats();
        assert!(s.active_slots <= 2, "active_slots={} should be <= 2", s.active_slots);
        assert_eq!(s.evictions, 0);
        assert!(
            s.uncached_fallbacks >= 8,
            "uncached_fallbacks={} should be >= 8",
            s.uncached_fallbacks
        );

        // Scroll stops on key 10: Frame 11 repeats key 10 -> admitted (MissPopulate)!
        cache.begin_frame();
        let f11 = cache
            .lookup_or_acquire(
                &mut allocs,
                10,
                ext,
                |n, _| {
                    *n += 1;
                    Ok(*n)
                },
                |_, _| {},
            )
            .unwrap();
        assert!(
            matches!(f11, Some((false, _))),
            "repeated key after scroll stops must populate"
        );
        cache.commit_pending();

        // Frame 12 repeats key 10 -> 100% cache HIT!
        cache.begin_frame();
        let f12 = cache
            .lookup_or_acquire(
                &mut allocs,
                10,
                ext,
                |_, _| panic!("frame 12 must hit cache without allocating"),
                |_, _| {},
            )
            .unwrap();
        assert!(matches!(f12, Some((true, _))), "frame 12 must hit cache");
        cache.commit_pending();
    }

    #[test]
    fn budget_cap_enforced_and_lru_evicts_only_retired_slots() {
        let mut cache: RoiCache<()> = RoiCache::new();
        // 512x512 RGBA8 = 1 MiB per slot -> at most 4 slots fit in 4 MiB!
        let one_mib = vk::Extent2D {
            width: 512,
            height: 512,
        };
        cache.begin_frame(); // frame 1
        for k in 1..=4u128 {
            assert!(cache
                .lookup_or_acquire(&mut (), k, one_mib, |_, _| Ok(()), |_, _| {})
                .unwrap()
                .is_some());
        }
        cache.commit_pending();
        assert_eq!(cache.stats().used_bytes, MAX_ROI_BYTES);
        assert_eq!(cache.stats().active_slots, 4);

        // 5th 1 MiB slot on frame 1 must NOT exceed 4 MiB budget -> uncached fallback.
        assert!(cache
            .lookup_or_acquire(&mut (), 5, one_mib, |_, _| Ok(()), |_, _| {})
            .unwrap()
            .is_none());
        assert_eq!(cache.stats().used_bytes, MAX_ROI_BYTES);
        assert_eq!(cache.stats().uncached_fallbacks, 1);

        // Oversized single ROI (> 4 MiB, e.g. 2048x1024 = 8 MiB) must always fall back.
        let eight_mib = vk::Extent2D {
            width: 2048,
            height: 1024,
        };
        assert!(cache
            .lookup_or_acquire(&mut (), 6, eight_mib, |_, _| Ok(()), |_, _| {})
            .unwrap()
            .is_none());
        assert_eq!(cache.stats().used_bytes, MAX_ROI_BYTES);

        // Touch keys 2, 3, 4 on frame 3 so only key 1 is retired on frame 5.
        cache.begin_frame(); // frame 2
        cache.commit_pending();
        cache.begin_frame(); // frame 3
        for k in 2..=4u128 {
            let hit = cache
                .lookup_or_acquire(&mut (), k, one_mib, |_, _| Ok(()), |_, _| {})
                .unwrap();
            assert!(matches!(hit, Some((true, _))));
        }
        cache.commit_pending();
        cache.begin_frame(); // frame 4
        cache.commit_pending();
        cache.begin_frame(); // frame 5 -> key 1 has age 4 (>3), keys 2..4 have age 2 (<=3).

        // Requesting a 2 MiB slot (1024x512) cannot fit because only 1 MiB (key 1) is retired!
        // Must NOT evict key 1 needlessly.
        let two_mib = vk::Extent2D {
            width: 1024,
            height: 512,
        };
        assert!(cache
            .lookup_or_acquire(&mut (), 7, two_mib, |_, _| Ok(()), |_, _| {})
            .unwrap()
            .is_none());
        assert_eq!(cache.stats().evictions, 0);
        // Key 1 must still be intact!
        assert!(matches!(
            cache
                .lookup_or_acquire(&mut (), 1, one_mib, |_, _| Ok(()), |_, _| {})
                .unwrap(),
            Some((true, _))
        ));
        cache.commit_pending();
    }

    #[test]
    fn failed_record_rolls_back_pending_entries_without_exposing_uninitialized_blur() {
        let mut cache: RoiCache<u32> = RoiCache::new();
        let ext = vk::Extent2D {
            width: 128,
            height: 64,
        };
        let mut allocs = 0u32;

        // Frame 1: first backdrop populates key 42, then record fails before GPU copy/submit.
        cache.begin_frame();
        let f1 = cache
            .lookup_or_acquire(
                &mut allocs,
                42,
                ext,
                |n, _| {
                    *n += 1;
                    Ok(*n)
                },
                |_, _| {},
            )
            .unwrap();
        assert!(matches!(f1, Some((false, &1))));
        assert_eq!(cache.stats().active_slots, 1);
        cache.discard_pending();
        assert_eq!(cache.stats().active_slots, 0, "rolled-back slot must not appear live");

        // Frame 2: retrying key 42 must NOT hit the uninitialized slot; it must MissPopulate
        // and reuse the already-allocated slot without leaking VRAM or allocating again.
        cache.begin_frame();
        let f2 = cache
            .lookup_or_acquire(
                &mut allocs,
                42,
                ext,
                |_, _| panic!("rolled-back unsubmitted slot should be reused without reallocating"),
                |_, _| {},
            )
            .unwrap();
        assert!(
            matches!(f2, Some((false, &1))),
            "retry after failed record must be MissPopulate, never Hit"
        );
        // Even if caller forgets to call discard_pending() and jumps straight to Frame 3,
        // begin_frame() defensively discards uncommitted entries.
        cache.begin_frame();
        let f3 = cache
            .lookup_or_acquire(
                &mut allocs,
                42,
                ext,
                |_, _| panic!("uncommitted slot should be reused without reallocating"),
                |_, _| {},
            )
            .unwrap();
        assert!(matches!(f3, Some((false, &1))));
        cache.commit_pending();
        assert_eq!(cache.stats().active_slots, 1);

        // Frame 4: now that Frame 3 committed, key 42 is a real Hit.
        cache.begin_frame();
        let f4 = cache
            .lookup_or_acquire(&mut allocs, 42, ext, |_, _| panic!("must hit"), |_, _| {})
            .unwrap();
        assert!(matches!(f4, Some((true, &1))));
        // Populate a second key 99 in the same frame, then fail recording: key 42 must stay
        // valid while key 99 is rolled back.
        let f4_b = cache
            .lookup_or_acquire(
                &mut allocs,
                99,
                ext,
                |n, _| {
                    *n += 1;
                    Ok(*n)
                },
                |_, _| {},
            )
            .unwrap();
        assert!(matches!(f4_b, Some((false, &2))));
        cache.discard_pending();

        // Frame 5: key 42 still hits; key 99 misses and reuses slot #2.
        cache.begin_frame();
        assert!(matches!(
            cache
                .lookup_or_acquire(&mut allocs, 42, ext, |_, _| panic!("must hit"), |_, _| {})
                .unwrap(),
            Some((true, &1))
        ));
        assert!(matches!(
            cache
                .lookup_or_acquire(&mut allocs, 99, ext, |_, _| panic!("must reuse"), |_, _| {})
                .unwrap(),
            Some((false, &2))
        ));
        cache.commit_pending();

        // Simulate post-record queue_submit failure on Frame 5: discard_last_frame invalidates
        // key 99 (populated on Frame 5) while keeping key 42 (populated on Frame 3) valid and
        // retaining slot #2's storage until fences retire (> MAX_IN_FLIGHT_FRAMES).
        cache.discard_last_frame();
        cache.begin_frame(); // Frame 6
        assert!(matches!(
            cache
                .lookup_or_acquire(&mut allocs, 42, ext, |_, _| panic!("must hit"), |_, _| {})
                .unwrap(),
            Some((true, &1))
        ));
        let f6_99 = cache
            .lookup_or_acquire(
                &mut allocs,
                99,
                ext,
                |n, _| {
                    *n += 1;
                    Ok(*n)
                },
                |_, _| {},
            )
            .unwrap();
        // Slot #2 is still within MAX_IN_FLIGHT_FRAMES after submit failure, so a fresh slot
        // #3 is allocated rather than overwriting slot #2 while fences might still be active.
        assert!(matches!(f6_99, Some((false, &3))));
        assert_eq!(allocs, 3);
        cache.commit_pending();
    }

    #[test]
    fn mixed_stationary_and_scrolling_rois_preserve_scroll_guard_and_stationary_hits() {
        let mut cache: RoiCache<u32> = RoiCache::new();
        let ext = vk::Extent2D {
            width: 128,
            height: 64,
        };
        let mut allocs = 0u32;
        const STATIONARY: u128 = 0xAA00;

        // Warm up stationary blur ROI + initial scrolling ROI on Frame 1.
        cache.begin_frame();
        assert!(matches!(
            cache
                .lookup_or_acquire(
                    &mut allocs,
                    STATIONARY,
                    ext,
                    |n, _| {
                        *n += 1;
                        Ok(*n)
                    },
                    |_, _| {},
                )
                .unwrap(),
            Some((false, _))
        ));
        assert!(matches!(
            cache
                .lookup_or_acquire(
                    &mut allocs,
                    1,
                    ext,
                    |n, _| {
                        *n += 1;
                        Ok(*n)
                    },
                    |_, _| {},
                )
                .unwrap(),
            Some((false, _))
        ));
        cache.commit_pending();

        // Frames 2..=15: stationary blur hits EVERY frame while second blur scrolls
        // continuously (keys 2..=15). The hot stationary hit must NOT reset the scroll
        // guard; scrolling keys must bypass caching from frame 3 onward with 0 evictions.
        let mut stationary_hits = 0u32;
        let mut scroll_bypasses = 0u32;
        for frame_k in 2..=15u128 {
            cache.begin_frame();
            let s_res = cache
                .lookup_or_acquire(
                    &mut allocs,
                    STATIONARY,
                    ext,
                    |_, _| panic!("stationary ROI must always hit"),
                    |_, _| {},
                )
                .unwrap();
            assert!(matches!(s_res, Some((true, _))));
            stationary_hits += 1;

            let d_res = cache
                .lookup_or_acquire(
                    &mut allocs,
                    frame_k,
                    ext,
                    |n, _| {
                        *n += 1;
                        Ok(*n)
                    },
                    |_, _| {},
                )
                .unwrap();
            if d_res.is_none() {
                scroll_bypasses += 1;
            }
            cache.commit_pending();
        }
        assert_eq!(stationary_hits, 14);
        assert_eq!(scroll_bypasses, 13, "frames 3..=15 must bypass novel scrolling keys");
        assert!(
            cache.stats().active_slots <= 3,
            "active_slots={} should stay bounded (stationary + <=2 pre-guard scroll frames)",
            cache.stats().active_slots
        );
        assert_eq!(cache.stats().evictions, 0, "mixed scroll must not thrash/evict");

        // Scroll stops on key 15 -> Frame 16 repeats key 15 -> admitted immediately
        // (reusing retired pre-guard scroll slot 1 with 0 new allocations), while
        // stationary ROI still hits!
        cache.begin_frame();
        assert!(matches!(
            cache
                .lookup_or_acquire(&mut allocs, STATIONARY, ext, |_, _| panic!("must hit"), |_, _| {})
                .unwrap(),
            Some((true, _))
        ));
        let settle = cache
            .lookup_or_acquire(
                &mut allocs,
                15,
                ext,
                |_, _| panic!("should reuse retired scroll slot without new alloc"),
                |_, _| {},
            )
            .unwrap();
        assert!(matches!(settle, Some((false, _))));
        cache.commit_pending();

        // Frame 17: BOTH stationary ROI and settled ROI hit 100%!
        cache.begin_frame();
        assert!(matches!(
            cache
                .lookup_or_acquire(&mut allocs, STATIONARY, ext, |_, _| panic!("must hit"), |_, _| {})
                .unwrap(),
            Some((true, _))
        ));
        assert!(matches!(
            cache
                .lookup_or_acquire(&mut allocs, 15, ext, |_, _| panic!("must hit"), |_, _| {})
                .unwrap(),
            Some((true, _))
        ));
        cache.commit_pending();
    }
}
