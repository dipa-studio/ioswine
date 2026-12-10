//! Immutable op10 images and atom-aligned staging slices, held through submission.
use super::*;
use std::{cell::RefCell, ops::Range, rc::Weak};

const PAGE: u64 = 2 << 20;
const WARM_BYTES: u64 = 8 << 20;

struct Space(RefCell<Vec<Range<u64>>>);
impl Space {
    fn new(size: u64) -> Self {
        Self(RefCell::new(vec![0..size]))
    }
    fn reserve(&self, size: u64, align: u64) -> Option<Range<u64>> {
        let mut free = self.0.borrow_mut();
        for i in 0..free.len() {
            let r = free[i].clone();
            let Some(start) = r.start.checked_next_multiple_of(align) else {
                continue;
            };
            let Some(end) = start.checked_add(size) else {
                continue;
            };
            if end > r.end {
                continue;
            }
            free.remove(i);
            if end < r.end {
                free.insert(i, end..r.end);
            }
            if r.start < start {
                free.insert(i, r.start..start);
            }
            return Some(start..end);
        }
        None
    }
    fn release(&self, mut r: Range<u64>) {
        let mut free = self.0.borrow_mut();
        let mut i = free.partition_point(|other| other.start < r.start);
        if i > 0 && free[i - 1].end == r.start {
            i -= 1;
            r.start = free.remove(i).start;
        }
        if i < free.len() && free[i].start == r.end {
            r.end = free.remove(i).end;
        }
        free.insert(i, r);
    }
}

struct Page<T> {
    object: T,
    space: Space,
    size: u64,
    _scope: Scope,
}
struct Slice<T> {
    page: Rc<Page<T>>,
    range: Range<u64>,
}
impl<T> Drop for Slice<T> {
    fn drop(&mut self) {
        self.page.space.release(self.range.clone());
    }
}

struct Pages<T> {
    active: Vec<Weak<Page<T>>>,
    warm: Vec<Rc<Page<T>>>,
}
impl<T> Default for Pages<T> {
    fn default() -> Self {
        Self {
            active: Vec::new(),
            warm: Vec::new(),
        }
    }
}
impl<T> Pages<T> {
    fn discard_idle(&mut self) -> bool {
        let before = self.warm.len();
        self.warm.retain(|p| Rc::strong_count(p) != 1);
        self.warm.len() != before
    }
    fn alloc(
        &mut self,
        size: u64,
        align: u64,
        warm_bytes: u64,
        compatible: impl Fn(&T) -> bool,
        create: impl FnOnce(u64) -> Result<(Scope, T)>,
    ) -> Result<Slice<T>> {
        let capacity = PAGE.max(size);
        for page in self.active.iter().filter_map(Weak::upgrade) {
            // Don't pin the backing of a retired large photo with one long-lived glyph.
            if size <= PAGE && page.size > PAGE {
                continue;
            }
            if compatible(&page.object) {
                if let Some(range) = page.space.reserve(size, align) {
                    return Ok(Slice { page, range });
                }
            }
        }
        let (scope, object) = create(capacity)?;
        let page = Rc::new(Page {
            space: Space::new(capacity),
            object,
            size: capacity,
            _scope: scope,
        });
        let range = page.space.reserve(size, align).unwrap();
        // The cache itself is bounded even when the last upload of a large burst
        // is followed by a long idle period. Other pages live only through their slices.
        if capacity <= warm_bytes {
            while capacity + self.warm.iter().map(|p| p.size).sum::<u64>() > warm_bytes {
                self.warm.remove(0);
            }
            self.warm.push(page.clone());
        }
        self.active.retain(|p| p.strong_count() != 0);
        self.active.push(Rc::downgrade(&page));
        Ok(Slice { page, range })
    }
}

struct Staging {
    buf: Buffer,
    ptr: *mut u8,
}
pub(super) struct Upload {
    image: vk::Image,
    extent: vk::Extent3D,
    src: Slice<Staging>,
    _resident: Rc<Scope>,
}

#[derive(Default)]
pub(super) struct Uploads {
    memory: Pages<(u32, vk::DeviceMemory)>,
    staging: Pages<Staging>,
    pending: Vec<Upload>,
    flush: Vec<vk::MappedMemoryRange<'static>>,
    barriers: Vec<vk::ImageMemoryBarrier<'static>>,
}
impl Uploads {
    pub(super) unsafe fn bind_image(
        &mut self,
        g: &Gpu,
        scope: &mut Scope,
        image: vk::Image,
    ) -> Result<()> {
        let d = &g.device;
        let mut dedicated = vk::MemoryDedicatedRequirements::default();
        let mut requirements = vk::MemoryRequirements2::default().push_next(&mut dedicated);
        d.get_image_memory_requirements2(
            &vk::ImageMemoryRequirementsInfo2::default().image(image),
            &mut requirements,
        );
        let req = requirements.memory_requirements;
        let ty = (0..g.mem.memory_type_count)
            .rev()
            .filter(|i| req.memory_type_bits & (1 << i) != 0)
            .max_by_key(|i| {
                g.mem.memory_types[*i as usize]
                    .property_flags
                    .contains(vk::MemoryPropertyFlags::DEVICE_LOCAL)
            })
            .ok_or("no compatible sampled image memory")?;
        let info = vk::MemoryAllocateInfo::default().memory_type_index(ty);
        if dedicated.requires_dedicated_allocation != 0 {
            let mut dedicate = vk::MemoryDedicatedAllocateInfo::default().image(image);
            let mem = d.allocate_memory(
                &info.allocation_size(req.size).push_next(&mut dedicate),
                None,
            )?;
            scope.own_memory(move |d| d.free_memory(mem, None));
            d.bind_image_memory(image, mem, 0)?;
        } else {
            // These blocks contain only optimal-tiled images; no buffer/image granularity padding.
            let slice = self.memory.alloc(
                req.size,
                req.alignment,
                WARM_BYTES,
                |(t, _)| *t == ty,
                |n| {
                    let mem = d.allocate_memory(&info.allocation_size(n), None)?;
                    let mut s = Scope::new(d);
                    s.own(move |d| d.free_memory(mem, None));
                    Ok((s, (ty, mem)))
                },
            )?;
            d.bind_image_memory(image, slice.page.object.1, slice.range.start)?;
            scope.own_memory(move |_| drop(slice));
        }
        Ok(())
    }

    pub(super) unsafe fn stage(
        &mut self,
        g: &Gpu,
        image: vk::Image,
        extent: vk::Extent3D,
        resident: Rc<Scope>,
        bytes: &[u8],
    ) -> Result<()> {
        let atom = g.limits.non_coherent_atom_size.max(4);
        let size = (bytes.len() as u64).next_multiple_of(atom);
        self.pending.try_reserve(1)?;
        // A 1440x3200 upload is ~17.6 MiB. Keep space for one being filled
        // while the previous frame owns the other, plus the small-page cache.
        // Larger one-off photos remain transient. No allocation is speculative.
        let warm_bytes = if size > WARM_BYTES && size <= 20 << 20 {
            2 * size + WARM_BYTES
        } else {
            WARM_BYTES
        };
        let src = self.staging.alloc(
            size,
            atom,
            warm_bytes,
            |_| true,
            |n| {
                let mut scope = Scope::new(&g.device);
                let buf = g.buffer(
                    &mut scope,
                    vk::BufferUsageFlags::TRANSFER_SRC,
                    n as usize,
                    None,
                )?;
                let ptr = g
                    .device
                    .map_memory(buf.mem, 0, vk::WHOLE_SIZE, vk::MemoryMapFlags::empty())?
                    .cast();
                scope.own(move |d| d.unmap_memory(buf.mem));
                Ok((scope, Staging { buf, ptr }))
            },
        )?;
        let staging = &src.page.object;
        std::ptr::copy_nonoverlapping(
            bytes.as_ptr(),
            staging.ptr.add(src.range.start as usize),
            bytes.len(),
        );
        self.pending.push(Upload {
            src,
            image,
            extent,
            _resident: resident,
        });
        Ok(())
    }
    pub(super) fn discard_pending(&mut self) {
        self.pending.clear();
    }
    pub(super) fn cancel(&mut self, image: vk::Image) {
        if let Some(i) = self.pending.iter().position(|u| u.image == image) {
            self.pending.swap_remove(i);
        }
    }
}

impl Gpu {
    pub(super) fn with_upload_cache_retry<T>(
        &self,
        mut create: impl FnMut() -> Result<T>,
    ) -> Result<T> {
        let error = match create() {
            Ok(value) => return Ok(value),
            Err(error) => error,
        };
        let oom = matches!(
            error.downcast_ref::<vk::Result>().copied(),
            Some(vk::Result::ERROR_OUT_OF_DEVICE_MEMORY | vk::Result::ERROR_OUT_OF_HOST_MEMORY)
        );
        if oom {
            let mut uploads = self.uploads.borrow_mut();
            // Both pools can draw from the same heap. Only idle pages can be
            // dropped; submitted copies and live texture bindings own slices.
            let freed = uploads.staging.discard_idle() | uploads.memory.discard_idle();
            drop(uploads);
            if freed {
                return create();
            }
        }
        Err(error)
    }
    #[cfg(target_os = "android")]
    pub(super) fn take_slot_uploads(&self, retired: &mut Vec<Upload>) {
        debug_assert!(retired.is_empty());
        std::mem::swap(retired, &mut self.uploads.borrow_mut().pending);
    }
    pub(super) unsafe fn record_uploads(&self, cmd: vk::CommandBuffer) -> Result<()> {
        let mut uploads = self.uploads.borrow_mut();
        let Uploads {
            pending,
            flush,
            barriers,
            ..
        } = &mut *uploads;
        if pending.is_empty() {
            return Ok(());
        }
        // Slices occupy whole non-coherent atoms, including any padding. Never
        // flush an atom that is being read by a previous frame on this page.
        flush.clear();
        flush.extend(pending.iter().filter_map(|u| {
            let buf = u.src.page.object.buf;
            (!buf.coherent).then(|| {
                mapped(buf.mem)
                    .offset(u.src.range.start)
                    .size(u.src.range.end - u.src.range.start)
            })
        }));
        if !flush.is_empty() {
            self.device.flush_mapped_memory_ranges(flush)?;
        }
        barriers.clear();
        barriers.try_reserve(pending.len())?;
        barriers.extend(pending.iter().map(|u| {
            vk::ImageMemoryBarrier::default()
                .image(u.image)
                .subresource_range(color_range())
                .src_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
                .dst_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
                .old_layout(U)
                .new_layout(DST)
                .dst_access_mask(vk::AccessFlags::TRANSFER_WRITE)
        }));
        let d = &self.device;
        d.cmd_pipeline_barrier(
            cmd,
            vk::PipelineStageFlags::TOP_OF_PIPE,
            vk::PipelineStageFlags::TRANSFER,
            vk::DependencyFlags::empty(),
            &[],
            &[],
            barriers,
        );
        for (u, barrier) in pending.iter().zip(barriers.iter_mut()) {
            let copy = color_copy(u.extent).buffer_offset(u.src.range.start);
            d.cmd_copy_buffer_to_image(cmd, u.src.page.object.buf.h, u.image, DST, &[copy]);
            *barrier = barrier
                .old_layout(DST)
                .new_layout(vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL)
                .src_access_mask(vk::AccessFlags::TRANSFER_WRITE)
                .dst_access_mask(vk::AccessFlags::SHADER_READ);
        }
        d.cmd_pipeline_barrier(
            cmd,
            vk::PipelineStageFlags::TRANSFER,
            vk::PipelineStageFlags::VERTEX_SHADER | vk::PipelineStageFlags::FRAGMENT_SHADER,
            vk::DependencyFlags::empty(),
            &[],
            &[],
            barriers,
        );
        Ok(())
    }
    /// Called only after successful queue_submit. Recording failures can retry the same bytes.
    pub(super) fn submitted_uploads(&self, flight: &mut Scope) {
        let pending = std::mem::take(&mut self.uploads.borrow_mut().pending);
        if !pending.is_empty() {
            flight.own(move |_| drop(pending));
        }
    }
    #[cfg(test)]
    pub(crate) fn pending_upload_count(&self) -> usize {
        self.uploads.borrow().pending.len()
    }
    pub fn cancel_upload(&self, resource: &Resource) {
        if let Some(image) = resource.image {
            self.uploads.borrow_mut().cancel(image);
        }
    }
    pub fn sync_uploads(&self) -> Result<()> {
        if self.uploads.borrow().pending.is_empty() {
            return self.sync();
        }
        unsafe {
            let mut flight = Scope::new(&self.device);
            let cmd = self.begin(&mut flight)?;
            self.record_uploads(cmd)?;
            self.finish(cmd, &mut flight)
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn staging_reuse_after_growth_shrink_and_failed_allocation() -> Result<()> {
        let g = Gpu::open()?;
        let upload = |w: u32, h: u32| -> Result<_> {
            let image = g.texture(70, w, h, &vec![43; w as usize * h as usize * 4])?;
            let uploads = g.uploads.borrow();
            let slice = &uploads.pending.last().unwrap().src;
            Ok((image, slice.page.object.buf.h, slice.range.start))
        };
        let (small, small_buf, start) = upload(7, 3)?;
        // Force a new page and inject a Vulkan OOM without exhausting host memory.
        let failed = g.with_upload_cache_retry(|| {
            g.uploads.borrow_mut().staging.alloc(
                PAGE * 2,
                4,
                WARM_BYTES,
                |_| true,
                |_| Err(vk::Result::ERROR_OUT_OF_DEVICE_MEMORY.into()),
            )
        });
        assert!(failed.is_err());
        let (other, other_buf, offset) = upload(1, 1)?;
        assert_eq!(other_buf, small_buf);
        assert!(offset >= start + 7 * 3 * 4);
        g.cancel_upload(&other);
        g.sync_uploads()?;
        // Above the old 8 MiB warm cutoff, both staging pages survive retirement.
        let (large, big_buf, _) = upload(2048, 1152)?;
        assert_ne!(big_buf, small_buf);
        let (second, big_buf2, _) = upload(2048, 1152)?;
        assert_ne!(big_buf2, big_buf);
        g.sync_uploads()?;
        drop((large, second));
        let (_, tiny_buf, tiny_start) = upload(3, 5)?;
        assert_eq!((tiny_buf, tiny_start), (small_buf, start));
        let (_, grown_buf, _) = upload(2048, 1143)?;
        assert_eq!(grown_buf, big_buf);
        let (_, grown_buf2, _) = upload(2048, 1152)?;
        assert_eq!(grown_buf2, big_buf2);
        g.sync_uploads()?;
        drop(small);
        // An OOM may evict fully retired pages, then retry exactly once. Use
        // the actual warmed staging pool and fail both attempts deterministically.
        let mut attempts = 0;
        let failed = g.with_upload_cache_retry(|| {
            g.uploads.borrow_mut().staging.alloc(
                32 << 20,
                4,
                WARM_BYTES,
                |_| true,
                |_| {
                    attempts += 1;
                    Err(vk::Result::ERROR_OUT_OF_DEVICE_MEMORY.into())
                },
            )
        });
        assert!(failed.is_err());
        assert_eq!(attempts, 2);
        assert!(g.uploads.borrow().staging.warm.is_empty());
        Ok(())
    }

    #[test]
    fn submitted_staging_and_image_survive_release_until_fence() -> Result<()> {
        let g = Gpu::open()?;
        let first = g.texture(70, 5, 1, &[19; 20])?;
        let resident = Rc::downgrade(&first._resources);
        let (staging, offset) = {
            let uploads = g.uploads.borrow();
            let src = &uploads.pending[0].src;
            (src.page.object.buf.h, src.range.start)
        };
        unsafe {
            let d = &g.device;
            let mut slot = Scope::new(d);
            let read = g.buffer(&mut slot, vk::BufferUsageFlags::TRANSFER_DST, 20, None)?;
            let cmd = g.begin(&mut slot)?;
            g.record_uploads(cmd)?;
            d.cmd_copy_buffer(
                cmd,
                staging,
                read.h,
                &[vk::BufferCopy::default().src_offset(offset).size(20)],
            );
            d.cmd_pipeline_barrier(
                cmd,
                vk::PipelineStageFlags::TRANSFER,
                vk::PipelineStageFlags::HOST,
                vk::DependencyFlags::empty(),
                &[vk::MemoryBarrier::default()
                    .src_access_mask(vk::AccessFlags::TRANSFER_WRITE)
                    .dst_access_mask(vk::AccessFlags::HOST_READ)],
                &[],
                &[],
            );
            d.end_command_buffer(cmd)?;
            let fence = d.create_fence(&vk::FenceCreateInfo::default(), None)?;
            slot.own(move |d| d.destroy_fence(fence, None));
            d.queue_submit(
                g.queue,
                &[vk::SubmitInfo::default().command_buffers(&[cmd])],
                fence,
            )?;
            let mut flight = Scope::new(d);
            g.submitted_uploads(&mut flight);

            // Same order as an enqueue-only frame, immediate op7 and next op10.
            g.cancel_upload(&first);
            drop(first);
            let still_owned = resident.upgrade().is_some();
            let second = g.texture(70, 5, 1, &[83; 20]);
            d.wait_for_fences(&[fence], true, u64::MAX)?;
            let second = second?;
            let uploads = g.uploads.borrow();
            let next = &uploads.pending[0].src;
            assert_ne!(
                (staging, offset),
                (next.page.object.buf.h, next.range.start)
            );
            drop(uploads);
            assert!(still_owned);
            assert_eq!(g.read_buffer(read)?, [19; 20]);
            drop(flight);
            assert!(resident.upgrade().is_none());
            g.cancel_upload(&second);
        }
        Ok(())
    }
}
