//! Single-level RGBA8 Android scanout targets. The same import, ownership
//! barriers and binary sync-file semaphores are exercised by the headless test.
use super::*;
use crate::scene_identity::{ClassicRun, CompletedFrame};
use crate::stage_profile::SubmitTiming;
use crate::FrameError;
use ash::{
    android::external_memory_android_hardware_buffer as ahb, khr::external_semaphore_fd as syncfd,
};
use libloading::Library;
mod presenter;
mod profile;
mod timeline;
use std::{
    ffi::c_void,
    os::fd::{AsRawFd, FromRawFd, IntoRawFd, OwnedFd},
    ptr,
    time::Duration,
};

pub(super) const FORMAT: vk::Format = vk::Format::R8G8B8A8_UNORM;
const HANDLE: vk::ExternalMemoryHandleTypeFlags =
    vk::ExternalMemoryHandleTypeFlags::ANDROID_HARDWARE_BUFFER_ANDROID;
const SYNC: vk::ExternalSemaphoreHandleTypeFlags = vk::ExternalSemaphoreHandleTypeFlags::SYNC_FD;
const FOREIGN: u32 = vk::QUEUE_FAMILY_FOREIGN_EXT;
const TIMEOUT: u64 = 2_000_000_000;
const USAGE: u64 = (1 << 8) | (1 << 9) | (1 << 11); // sampled, framebuffer, composer overlay
const CPU_READ: u64 = 2;
fn image_usage() -> vk::ImageUsageFlags {
    vk::ImageUsageFlags::COLOR_ATTACHMENT
        | vk::ImageUsageFlags::SAMPLED
        | vk::ImageUsageFlags::TRANSFER_SRC
}
pub(super) fn extensions() -> [&'static CStr; 3] {
    [
        ahb::NAME,
        syncfd::NAME,
        ash::ext::queue_family_foreign::NAME,
    ]
}

#[repr(C)]
#[derive(Default, Clone, Copy)]
struct Desc {
    width: u32,
    height: u32,
    layers: u32,
    format: u32,
    usage: u64,
    stride: u32,
    rfu0: u32,
    rfu1: u64,
}
type Ahb = *mut vk::AHardwareBuffer;
pub struct Api {
    pub(super) resident_present: bool,
    external: ahb::Device,
    fd: syncfd::Device,
    gralloc_usage: u64,
    allocate: unsafe extern "C" fn(*const Desc, *mut Ahb) -> i32,
    supported_desc: unsafe extern "C" fn(*const Desc) -> i32,
    release: unsafe extern "C" fn(Ahb),
    describe: unsafe extern "C" fn(Ahb, *mut Desc),
    send: unsafe extern "C" fn(Ahb, i32) -> i32,
    recv: unsafe extern "C" fn(i32, *mut Ahb) -> i32,
    lock: unsafe extern "C" fn(Ahb, u64, i32, *const c_void, *mut *mut c_void) -> i32,
    unlock: unsafe extern "C" fn(Ahb, *mut i32) -> i32,
    _android: Library,
}
impl Api {
    pub(super) unsafe fn supported(i: &Instance, p: vk::PhysicalDevice) -> bool {
        let Ok(ext) = i.enumerate_device_extension_properties(p) else {
            return false;
        };
        if !extensions().iter().all(|name| {
            ext.iter()
                .any(|e| CStr::from_ptr(e.extension_name.as_ptr()) == *name)
        }) {
            return false;
        }
        let mut props = vk::ExternalSemaphoreProperties::default();
        i.get_physical_device_external_semaphore_properties(
            p,
            &vk::PhysicalDeviceExternalSemaphoreInfo::default().handle_type(SYNC),
            &mut props,
        );
        props.external_semaphore_features.contains(
            vk::ExternalSemaphoreFeatureFlags::IMPORTABLE
                | vk::ExternalSemaphoreFeatureFlags::EXPORTABLE,
        )
    }
    pub(super) unsafe fn new(i: &Instance, p: vk::PhysicalDevice, d: &Device) -> Result<Self> {
        let mut ext = vk::PhysicalDeviceExternalImageFormatInfo::default().handle_type(HANDLE);
        let query = vk::PhysicalDeviceImageFormatInfo2::default()
            .format(FORMAT)
            .ty(vk::ImageType::TYPE_2D)
            .tiling(vk::ImageTiling::OPTIMAL)
            .usage(image_usage())
            .push_next(&mut ext);
        let mut usage = vk::AndroidHardwareBufferUsageANDROID::default();
        let mut external = vk::ExternalImageFormatProperties::default();
        i.get_physical_device_image_format_properties2(
            p,
            &query,
            &mut vk::ImageFormatProperties2::default()
                .push_next(&mut usage)
                .push_next(&mut external),
        )?;
        if !external
            .external_memory_properties
            .external_memory_features
            .contains(vk::ExternalMemoryFeatureFlags::IMPORTABLE)
        {
            return Err("RGBA8 AHB not importable".into());
        }
        // Use the existing gralloc allocation contract. Enable blit destinations only
        // when the extended import asks for no additional Android usage flags.
        let mut extra_usage = vk::AndroidHardwareBufferUsageANDROID::default();
        let mut extra_external = vk::ExternalImageFormatProperties::default();
        let resident_present = i
            .get_physical_device_image_format_properties2(
                p,
                &query.usage(image_usage() | vk::ImageUsageFlags::TRANSFER_DST),
                &mut vk::ImageFormatProperties2::default()
                    .push_next(&mut extra_usage)
                    .push_next(&mut extra_external),
            )
            .is_ok()
            && extra_usage.android_hardware_buffer_usage
                & !(usage.android_hardware_buffer_usage | USAGE)
                == 0
            && extra_external
                .external_memory_properties
                .external_memory_features
                .contains(vk::ExternalMemoryFeatureFlags::IMPORTABLE)
            && i.get_physical_device_format_properties(p, super::FORMAT)
                .optimal_tiling_features
                .contains(vk::FormatFeatureFlags::BLIT_SRC);
        let lib = Library::new("libandroid.so")?;
        Ok(Self {
            resident_present,
            external: ahb::Device::new(i, d),
            fd: syncfd::Device::new(i, d),
            gralloc_usage: usage.android_hardware_buffer_usage | USAGE,
            allocate: *lib.get(b"AHardwareBuffer_allocate\0")?,
            supported_desc: *lib.get(b"AHardwareBuffer_isSupported\0")?,
            release: *lib.get(b"AHardwareBuffer_release\0")?,
            describe: *lib.get(b"AHardwareBuffer_describe\0")?,
            send: *lib.get(b"AHardwareBuffer_sendHandleToUnixSocket\0")?,
            recv: *lib.get(b"AHardwareBuffer_recvHandleFromUnixSocket\0")?,
            lock: *lib.get(b"AHardwareBuffer_lock\0")?,
            unlock: *lib.get(b"AHardwareBuffer_unlock\0")?,
            _android: lib,
        })
    }
}

pub struct Target {
    blit_destination: bool,
    present_pipeline: Option<Pipeline>,
    raw: Ahb,
    desc: Desc,
    linear_filter: bool,
    image: vk::Image,
    view: vk::ImageView,
    scene: Option<scene::Canvas>,
    fb: vk::Framebuffer,
    pass: vk::RenderPass,
    cmd: vk::CommandBuffer,
    ready: vk::Semaphore,
    recycle: vk::Semaphore,
    done: vk::Fence,
    // Retain buffers and descriptors until this slot's graphics fence signals.
    in_flight: bool,
    uploads: Vec<upload::Upload>,
    temps: Scope,
    bindings: DrawBindingCache,
    binding_objects: Scope,
    witness: Option<Snapshot>,
    used: bool,
    _objects: Scope,
}
pub struct Snapshot {
    buffer: Buffer,
    _storage: Scope,
}
#[derive(Clone, Copy)]
enum Content<'a> {
    Resident(&'a images087::Image087, crate::wire087::ImageRef),
    Metal(
        &'a Pass<'a>,
        &'a HashMap<u32, Rc<Pipeline>>,
        &'a HashMap<u32, Resource>,
    ),
    Layers(&'a scene::Painter, &'a scene::Frame),
}
impl Content<'_> {
    fn dimensions(self) -> (u32, u32) {
        match self {
            Self::Resident(image, r) => image.size(r[1]).into(),
            Self::Metal(p, ..) => (p.w, p.h),
            Self::Layers(_, f) => (f.extent.width, f.extent.height),
        }
    }
    fn draws(self) -> usize {
        match self {
            Self::Resident(..) => 0,
            Self::Metal(p, ..) => p.draws.len(),
            Self::Layers(_, f) => f.paint.len(),
        }
    }
}
impl Snapshot {
    pub fn bytes(&self) -> usize {
        self.buffer.n as usize
    }
    pub fn bgra(&self, g: &Gpu) -> Result<Vec<u8>> {
        g.read_buffer_bgra(self.buffer)
    }
}
// A session holds Api and its DSO until every target and command resource is gone.
impl Target {
    unsafe fn new(g: &Gpu, w: u32, h: u32, cpu: bool) -> Result<Self> {
        let api = g.scanout.as_ref().ok_or("AHB or SYNC_FD unsupported")?;
        if w == 0 || h == 0 || w > 4096 || h > 4096 {
            return Err("invalid scanout extent".into());
        }
        let request = Desc {
            width: w,
            height: h,
            layers: 1,
            format: 1,
            usage: api.gralloc_usage | if cpu { CPU_READ } else { 0 },
            ..Default::default()
        };
        if (api.supported_desc)(&request) == 0 {
            return Err(format!("gralloc rejects RGBA8 {w}x{h} usage={:#x}", request.usage).into());
        }
        let mut s = Scope::new(&g.device);
        let mut raw = ptr::null_mut();
        let rc = (api.allocate)(&request, &mut raw);
        if rc != 0 || raw.is_null() {
            return Err(format!("AHardwareBuffer_allocate: {rc}").into());
        }
        let release = api.release;
        s.own(move |_| release(raw));
        let mut desc = Desc::default();
        (api.describe)(raw, &mut desc);
        if desc.width != w
            || desc.height != h
            || desc.layers != 1
            || desc.format != 1
            || desc.stride < w
            || u64::from(desc.stride) * u64::from(h) * 4 > 64 << 20
            || desc.usage & request.usage != request.usage
        {
            return Err("unexpected AHB description".into());
        }
        let mut fmt = vk::AndroidHardwareBufferFormatPropertiesANDROID::default();
        let mut props = vk::AndroidHardwareBufferPropertiesANDROID::default().push_next(&mut fmt);
        api.external
            .get_android_hardware_buffer_properties(raw, &mut props)?;
        let (size, types) = (props.allocation_size, props.memory_type_bits);
        if fmt.format != FORMAT
            || !fmt.format_features.contains(
                vk::FormatFeatureFlags::COLOR_ATTACHMENT | vk::FormatFeatureFlags::SAMPLED_IMAGE,
            )
            || size == 0
            || types == 0
        {
            return Err("AHB format or Vulkan usage mismatch".into());
        }
        let mut external = vk::ExternalMemoryImageCreateInfo::default().handle_types(HANDLE);
        let d = &g.device;
        let info = vk::ImageCreateInfo::default()
            .push_next(&mut external)
            .image_type(vk::ImageType::TYPE_2D)
            .format(FORMAT)
            .extent(vk::Extent3D {
                width: w,
                height: h,
                depth: 1,
            })
            .mip_levels(1)
            .array_layers(1)
            .samples(vk::SampleCountFlags::TYPE_1)
            .tiling(vk::ImageTiling::OPTIMAL)
            .usage(image_usage());
        let candidate = if api.resident_present
            && fmt
                .format_features
                .contains(vk::FormatFeatureFlags::BLIT_DST | vk::FormatFeatureFlags::TRANSFER_DST)
        {
            d.create_image(
                &info.usage(image_usage() | vk::ImageUsageFlags::TRANSFER_DST),
                None,
            )
            .ok()
        } else {
            None
        };
        let blit_destination = candidate.is_some();
        let image = match candidate {
            Some(image) => image,
            None => d.create_image(&info, None)?,
        };
        s.own(move |d| d.destroy_image(image, None));
        // Android imports are dedicated. Query memory type and actual allocation size from the AHB,
        // never get_image_memory_requirements on an unbound Android external image.
        let mut import = vk::ImportAndroidHardwareBufferInfoANDROID::default().buffer(raw);
        let mut dedicated = vk::MemoryDedicatedAllocateInfo::default().image(image);
        let mem = d.allocate_memory(
            &vk::MemoryAllocateInfo::default()
                .allocation_size(size)
                .memory_type_index(types.trailing_zeros())
                .push_next(&mut dedicated)
                .push_next(&mut import),
            None,
        )?;
        s.own(move |d| d.free_memory(mem, None));
        let n = s.cleanup.len();
        s.cleanup.swap(n - 2, n - 1);
        d.bind_image_memory(image, mem, 0)?;
        let view = d.create_image_view(
            &vk::ImageViewCreateInfo::default()
                .image(image)
                .format(FORMAT)
                .view_type(vk::ImageViewType::TYPE_2D)
                .subresource_range(color_range()),
            None,
        )?;
        s.own(move |d| d.destroy_image_view(view, None));
        let pass = g.color_pass(&mut s, FORMAT, 2, true, COLOR, COLOR)?;
        let fb = d.create_framebuffer(
            &vk::FramebufferCreateInfo::default()
                .render_pass(pass)
                .attachments(&[view])
                .width(w)
                .height(h)
                .layers(1),
            None,
        )?;
        s.own(move |d| d.destroy_framebuffer(fb, None));
        let cmd = g.command_buffer(&mut s)?;
        let mut export = vk::ExportSemaphoreCreateInfo::default().handle_types(SYNC);
        let ready = d.create_semaphore(
            &vk::SemaphoreCreateInfo::default().push_next(&mut export),
            None,
        )?;
        s.own(move |d| d.destroy_semaphore(ready, None));
        let recycle = d.create_semaphore(&vk::SemaphoreCreateInfo::default(), None)?;
        s.own(move |d| d.destroy_semaphore(recycle, None));
        let done = d.create_fence(&vk::FenceCreateInfo::default(), None)?;
        s.own(move |d| d.destroy_fence(done, None));
        Ok(Self {
            blit_destination,
            present_pipeline: None,
            raw,
            desc,
            linear_filter: fmt.format_features.contains(
                vk::FormatFeatureFlags::SAMPLED_IMAGE_FILTER_LINEAR
                    | vk::FormatFeatureFlags::COLOR_ATTACHMENT_BLEND,
            ),
            image,
            view,
            scene: None,
            fb,
            pass,
            cmd,
            ready,
            recycle,
            done,
            in_flight: false,
            uploads: Vec::new(),
            temps: Scope::new(d),
            bindings: Default::default(),
            binding_objects: Scope::new(&g.device),
            witness: None,
            used: false,
            _objects: s,
        })
    }
    unsafe fn wait_gpu(&mut self) -> Result<()> {
        if self.in_flight {
            self._objects
                .device
                .wait_for_fences(&[self.done], true, TIMEOUT)?;
            self.in_flight = false;
            self.uploads.clear();
            self.temps.clear();
        }
        Ok(())
    }
    unsafe fn poll_gpu(&mut self) -> Result<bool> {
        if !self.in_flight {
            return Ok(true);
        }
        if self._objects.device.get_fence_status(self.done)? {
            self.in_flight = false;
            self.uploads.clear();
            self.temps.clear();
            Ok(true)
        } else {
            Ok(false)
        }
    }
    fn validate(&self, content: Content<'_>) -> Result<()> {
        match content {
            Content::Resident(image, _) => {
                if content.dimensions() != (self.desc.width, self.desc.height)
                    || !matches!(image.metal, 70 | 80)
                    || image.samples != vk::SampleCountFlags::TYPE_1
                    || !(image.present_sampled || self.blit_destination && image.usage & 8 != 0)
                {
                    return Err("resident scanout format/extent/transfer unsupported".into());
                }
                Ok(())
            }
            Content::Metal(pass, ..) => pass.validate_scanout(self.desc.width, self.desc.height),
            Content::Layers(..) if content.dimensions() != (self.desc.width, self.desc.height) => {
                Err("layer scanout extent mismatch".into())
            }
            Content::Layers(..) if !self.linear_filter => Err(
                "scanout AHB does not support linear sampling and blending for layer composition"
                    .into(),
            ),
            Content::Layers(..) => Ok(()),
        }
    }
    unsafe fn sample_drawable(
        &mut self,
        g: &Gpu,
        image: &images087::Image087,
        r: crate::wire087::ImageRef,
    ) -> Result<()> {
        if !image.present_sampled {
            return Err("drawable has neither a blit nor a sampled presentation path".into());
        }
        if self.present_pipeline.is_none() {
            self.present_pipeline = Some(g.present_pipeline()?);
        }
        let [w, h] = image.size(r[1]);
        let cmd = self.cmd;
        let d = &g.device;
        let range = color_range().base_mip_level(r[1]).base_array_layer(r[2]);
        let view = image.view(g, &mut self.temps, range)?;
        let barrier = vk::ImageMemoryBarrier::default()
            .image(image.image)
            .subresource_range(range)
            .src_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
            .dst_queue_family_index(vk::QUEUE_FAMILY_IGNORED);
        let sampled = vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL;
        d.cmd_pipeline_barrier(
            cmd,
            vk::PipelineStageFlags::ALL_COMMANDS,
            vk::PipelineStageFlags::FRAGMENT_SHADER,
            vk::DependencyFlags::empty(),
            &[],
            &[],
            &[barrier
                .old_layout(images087::GENERAL)
                .new_layout(sampled)
                .src_access_mask(vk::AccessFlags::MEMORY_WRITE)
                .dst_access_mask(vk::AccessFlags::SHADER_READ)],
        );
        d.cmd_begin_render_pass(
            cmd,
            &vk::RenderPassBeginInfo::default()
                .framebuffer(self.fb)
                .render_pass(self.pass)
                .render_area(vk::Rect2D::default().extent(vk::Extent2D {
                    width: w,
                    height: h,
                }))
                .clear_values(&[vk::ClearValue::default()]),
            vk::SubpassContents::INLINE,
        );
        // The session owns the image through submit + fence; this slot owns its mip view.
        let resource = Resource {
            object: Sampled::Image(view, [w, h]),
            image: None,
            bytes: 0,
            _resources: Rc::new(Scope::new(d)),
        };
        g.draw(
            &mut self.temps,
            cmd,
            self.present_pipeline.as_ref().unwrap(),
            &present087::fullscreen(w, h),
            &HashMap::from([(1, resource)]),
            1,
            None,
            None,
        )?;
        d.cmd_end_render_pass(cmd);
        d.cmd_pipeline_barrier(
            cmd,
            vk::PipelineStageFlags::FRAGMENT_SHADER,
            vk::PipelineStageFlags::ALL_COMMANDS,
            vk::DependencyFlags::empty(),
            &[],
            &[],
            &[barrier
                .old_layout(sampled)
                .new_layout(images087::GENERAL)
                .src_access_mask(vk::AccessFlags::SHADER_READ)
                .dst_access_mask(vk::AccessFlags::MEMORY_READ | vk::AccessFlags::MEMORY_WRITE)],
        );
        Ok(())
    }
    unsafe fn record(&mut self, g: &Gpu, content: Content<'_>, read: bool) -> Result<()> {
        let (w, h) = content.dimensions();
        if self.bindings.entries.len() >= 16 || self.bindings.bytes >= 8 << 20 {
            self.bindings = Default::default();
            self.binding_objects = Scope::new(&g.device);
        }
        debug_assert!(!self.in_flight);
        let d = &g.device;
        let cmd = self.cmd;
        d.reset_command_buffer(cmd, vk::CommandBufferResetFlags::empty())?;
        d.begin_command_buffer(
            cmd,
            &vk::CommandBufferBeginInfo::default()
                .flags(vk::CommandBufferUsageFlags::ONE_TIME_SUBMIT),
        )?;
        g.record_uploads(cmd)?;
        let barrier = vk::ImageMemoryBarrier::default()
            .image(self.image)
            .subresource_range(color_range());
        let blit = matches!(content,Content::Resident(image,_) if self.blit_destination && image.usage&8!=0 && g.features087(image.format).contains(vk::FormatFeatureFlags::BLIT_SRC));
        let (output_stage, output_layout, output_access) = if blit {
            (
                vk::PipelineStageFlags::TRANSFER,
                DST,
                vk::AccessFlags::TRANSFER_WRITE,
            )
        } else {
            (
                vk::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT,
                COLOR,
                vk::AccessFlags::COLOR_ATTACHMENT_WRITE,
            )
        };
        d.cmd_pipeline_barrier(
            cmd,
            vk::PipelineStageFlags::TOP_OF_PIPE,
            output_stage,
            vk::DependencyFlags::empty(),
            &[],
            &[],
            &[barrier
                .src_queue_family_index(FOREIGN)
                .dst_queue_family_index(g.family)
                .old_layout(if self.used {
                    vk::ImageLayout::GENERAL
                } else {
                    U
                })
                .new_layout(output_layout)
                .dst_access_mask(output_access)],
        );
        match content {
            Content::Resident(image, r) if blit => {
                g.resident_barrier(cmd);
                let offsets = [
                    vk::Offset3D::default(),
                    vk::Offset3D {
                        x: w as i32,
                        y: h as i32,
                        z: 1,
                    },
                ];
                let target_layer = vk::ImageSubresourceLayers::default()
                    .aspect_mask(vk::ImageAspectFlags::COLOR)
                    .layer_count(1);
                let region = vk::ImageBlit::default()
                    .src_subresource(target_layer.mip_level(r[1]).base_array_layer(r[2]))
                    .dst_subresource(target_layer)
                    .src_offsets(offsets)
                    .dst_offsets(offsets);
                d.cmd_blit_image(
                    cmd,
                    image.image,
                    images087::GENERAL,
                    self.image,
                    DST,
                    &[region],
                    vk::Filter::NEAREST,
                );
            }
            Content::Resident(image, r) => self.sample_drawable(g, image, r)?,
            Content::Layers(painter, frame) => {
                if self.scene.is_none() {
                    self.scene = Some(scene::Canvas::new_rgba_transfer(
                        painter,
                        ioswine_backdrop::Texture {
                            image: self.image,
                            view: self.view,
                            area: vk::Rect2D::default().extent(frame.extent),
                        },
                    )?);
                }
                self.scene.as_mut().unwrap().record(painter, cmd, frame)?;
            }
            Content::Metal(pass, psos, resources) => {
                d.cmd_begin_render_pass(
                    cmd,
                    &vk::RenderPassBeginInfo::default()
                        .framebuffer(self.fb)
                        .render_pass(self.pass)
                        .render_area(vk::Rect2D::default().extent(vk::Extent2D {
                            width: pass.w,
                            height: pass.h,
                        }))
                        .clear_values(&[vk::ClearValue {
                            color: vk::ClearColorValue {
                                float32: pass.clear,
                            },
                        }]),
                    vk::SubpassContents::INLINE,
                );
                for draw in &pass.draws {
                    let bytes = draw.bindings.values().map(|b| b.len()).sum::<usize>();
                    let cacheable =
                        self.bindings.entries.len() < 16 && self.bindings.bytes + bytes <= 8 << 20;
                    g.draw(
                        if cacheable {
                            &mut self.binding_objects
                        } else {
                            &mut self.temps
                        },
                        cmd,
                        psos.get(&draw.pso).ok_or("unknown pipeline")?,
                        draw,
                        resources,
                        1,
                        cacheable.then_some(&mut self.bindings),
                        None,
                    )?;
                }
                d.cmd_end_render_pass(cmd);
            }
        }
        let (stage, layout, access) = if read {
            let n = w as usize * h as usize * 4;
            let mut storage = Scope::new(d);
            let buf = g.buffer(&mut storage, vk::BufferUsageFlags::TRANSFER_DST, n, None)?;
            let transition = barrier
                .src_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
                .dst_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
                .old_layout(COLOR)
                .new_layout(SRC)
                .src_access_mask(vk::AccessFlags::COLOR_ATTACHMENT_WRITE)
                .dst_access_mask(vk::AccessFlags::TRANSFER_READ);
            d.cmd_pipeline_barrier(
                cmd,
                vk::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT,
                vk::PipelineStageFlags::TRANSFER,
                vk::DependencyFlags::empty(),
                &[],
                &[],
                &[transition],
            );
            d.cmd_copy_image_to_buffer(
                cmd,
                self.image,
                SRC,
                buf.h,
                &[color_copy(vk::Extent3D {
                    width: w,
                    height: h,
                    depth: 1,
                })],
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
            self.witness = Some(Snapshot {
                buffer: buf,
                _storage: storage,
            });
            (
                vk::PipelineStageFlags::TRANSFER,
                SRC,
                vk::AccessFlags::TRANSFER_READ,
            )
        } else {
            self.witness = None;
            (output_stage, output_layout, output_access)
        };
        d.cmd_pipeline_barrier(
            cmd,
            stage,
            vk::PipelineStageFlags::BOTTOM_OF_PIPE,
            vk::DependencyFlags::empty(),
            &[],
            &[],
            &[barrier
                .src_queue_family_index(g.family)
                .dst_queue_family_index(FOREIGN)
                .old_layout(layout)
                .new_layout(vk::ImageLayout::GENERAL)
                .src_access_mask(access)],
        );
        d.end_command_buffer(cmd)?;
        Ok(())
    }

    unsafe fn submit_recorded(
        &mut self,
        g: &Gpu,
        released: Option<OwnedFd>,
    ) -> Result<Option<OwnedFd>> {
        let d = &g.device;
        let api = g.scanout.as_ref().unwrap();
        let wait = [self.recycle];
        let signal = [self.ready];
        let cmds = [self.cmd];
        let wait_stages =
            [vk::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT | vk::PipelineStageFlags::TRANSFER];
        let mut submit = vk::SubmitInfo::default()
            .command_buffers(&cmds)
            .signal_semaphores(&signal);
        if let Some(fd) = released {
            api.fd.import_semaphore_fd(
                &vk::ImportSemaphoreFdInfoKHR::default()
                    .semaphore(self.recycle)
                    .flags(vk::SemaphoreImportFlags::TEMPORARY)
                    .handle_type(SYNC)
                    .fd(fd.as_raw_fd()),
            )?;
            let _ = fd.into_raw_fd(); // vkImportSemaphoreFdKHR takes ownership on success
            submit = submit
                .wait_semaphores(&wait)
                .wait_dst_stage_mask(&wait_stages);
        }
        d.reset_fences(&[self.done])?;
        d.queue_submit(g.queue, &[submit], self.done)?;
        self.in_flight = true;
        g.take_slot_uploads(&mut self.uploads);
        self.used = true;
        let fd = api.fd.get_semaphore_fd(
            &vk::SemaphoreGetFdInfoKHR::default()
                .semaphore(self.ready)
                .handle_type(SYNC),
        )?;
        // SYNC_FD -1 is a valid already-signalled payload.
        Ok((fd >= 0).then(|| OwnedFd::from_raw_fd(fd)))
    }
}
impl Drop for Target {
    fn drop(&mut self) {
        if self.in_flight {
            unsafe {
                let _ = self
                    ._objects
                    .device
                    .wait_for_fences(&[self.done], true, u64::MAX);
            }
        }
    }
}
impl presenter::Peer {
    fn submit(
        &self,
        api: &Api,
        target: &Target,
        ready: Option<&OwnedFd>,
        frame: u64,
    ) -> Result<CompletedFrame> {
        let d = target.desc;
        let sent = self.frame(d.width, d.height, d.stride, ready, frame)?;
        let rc = unsafe { (api.send)(target.raw, self.as_raw_fd()) };
        if rc != 0 {
            return Err(format!("AHB sendHandle: {rc}").into());
        }
        Ok(sent)
    }
}

pub fn headless(layers: bool) -> Result<()> {
    // This CLI control has no listener/Activity. Bound even vendor gralloc calls.
    unsafe {
        libc::alarm(15);
    }
    let g = Gpu::open_with_scanout(true)?;
    eprintln!("AHB control: {}", g.identity);
    unsafe {
        let mut scene = if layers {
            Some(scene::Scene::new(&g)?)
        } else {
            None
        };
        let mut resources = HashMap::new();
        let psos = HashMap::new();
        let mut target = Target::new(&g, 64, 64, true)?;
        let api = g.scanout.as_ref().unwrap();
        let (peer, worker) = presenter::headless_peer()?;
        let mut released = None;
        for (frame, rgba) in [[255, 0, 0, 255], [0, 255, 255, 255], [128, 64, 192, 255]]
            .into_iter()
            .enumerate()
        {
            let pass = Pass {
                w: 64,
                h: 64,
                load: 2,
                store: true,
                clear: rgba.map(|v| f32::from(v) / 255.),
                input: &[],
                draws: vec![],
            };
            let packet;
            let (content, expected) = if let Some(scene) = scene.as_mut() {
                packet = scene::headless_fixture(&g, &mut resources, frame as u32)?;
                scene.prepare(&packet.frame)?;
                let mut expected = scene.readback(&g, &packet.frame)?;
                for px in expected.chunks_exact_mut(4) {
                    px.swap(0, 2);
                }
                (Content::Layers(&scene.painter, &packet.frame), expected)
            } else {
                (Content::Metal(&pass, &psos, &resources), rgba.repeat(4096))
            };
            target.validate(content)?;
            target.wait_gpu()?;
            target.record(&g, content, false)?;
            let ready = target.submit_recorded(&g, released.take())?;
            peer.submit(api, &target, ready.as_ref(), frame as u64 + 1)?;
            let incoming = presenter::headless_receive(&worker)?;
            if let Some(fd) = incoming.as_ref() {
                wait_fd(fd, Duration::from_secs(2))?;
            }
            let mut received = ptr::null_mut();
            let rc = (api.recv)(worker.as_raw_fd(), &mut received);
            if rc != 0 || received.is_null() {
                return Err(format!("NDK receiveHandle: {rc}").into());
            }
            let mut received_scope = Scope::new(&g.device);
            let release = api.release;
            received_scope.own(move |_| release(received));
            let mut pixels = ptr::null_mut();
            let rc = (api.lock)(
                received,
                CPU_READ,
                -1, // explicitly polled above; do not hand a borrowed FD to gralloc
                ptr::null(),
                &mut pixels,
            );
            if rc != 0 {
                return Err(format!("AHB CPU lock: {rc}").into());
            }
            let ok = !pixels.is_null()
                && (0..64).all(|y| {
                    std::slice::from_raw_parts(
                        pixels.cast::<u8>().add(y * target.desc.stride as usize * 4),
                        256,
                    ) == &expected[y * 256..(y + 1) * 256]
                });
            let mut fd = -1;
            let rc = (api.unlock)(received, &mut fd);
            released = (fd >= 0).then(|| OwnedFd::from_raw_fd(fd));
            if rc != 0 || !ok {
                return Err(
                    format!("AHB control mismatch/unlock: frame={frame} status={rc}").into(),
                );
            }
            if layers {
                println!("AHB scene frame={} texture+backdrop+foreground 4096/4096 stride={} acquire_fd={} release_fd={} NDK-handle-roundtrip",frame+1,target.desc.stride,ready.is_some(),released.is_some());
            } else {
                println!("AHB headless frame={} RGBA={rgba:?} 4096/4096 stride={} acquire_fd={} release_fd={} NDK-handle-roundtrip",frame+1,target.desc.stride,ready.is_some(),released.is_some());
            }
        }
        if let Some(fd) = released {
            wait_fd(&fd, Duration::from_secs(2))?;
        }
        println!("AHB import/render/reuse PASS; display unmeasured");
        libc::alarm(0);
    }
    Ok(())
}
fn wait_fd(fd: &OwnedFd, timeout: Duration) -> Result<()> {
    presenter::wait_fd(fd, timeout)
}

// Each occupied slot belongs to its exact submitted frame until a validated
// COMPLETE releases that frame. None inside Free means already signalled.
enum SlotState {
    Free(Option<OwnedFd>),
    Owned(u64),
}
struct OutputSlot {
    target: Target,
    state: SlotState,
    last_frame: u64,
    pending_classic: Option<String>,
    #[cfg(feature = "yattee-scroll")]
    pending_scroll: Option<String>,
}
impl OutputSlot {
    fn emit_receipts(&mut self) {
        if let Some(line) = self.pending_classic.take() {
            eprintln!("{line}");
        }
        #[cfg(feature = "yattee-scroll")]
        if let Some(line) = self.pending_scroll.take() {
            eprintln!("{line}");
        }
    }
}
pub struct Output {
    profile: Option<profile::Profile>,
    peer: presenter::Peer,
    classic: Option<ClassicRun>,
    #[cfg(feature = "yattee-scroll")]
    pub(crate) scroll: Option<crate::scroll_revision::ScrollRun>,
    slots: Vec<OutputSlot>,
    last_slot: Option<usize>,
    last: u64,
    pid: u32,
}
impl Output {
    pub(crate) fn present087(
        &mut self,
        g: &Gpu,
        resources: &HashMap<u32, Resource>,
        r: crate::wire087::ImageRef,
    ) -> std::result::Result<(), FrameError> {
        let image = images087::Image087::get(resources, r).map_err(FrameError::Rejected)?;
        self.submit(g, Content::Resident(image, r), false, false)?;
        Ok(())
    }
    pub fn new(g: &Gpu, pid: u32, w: u32, h: u32) -> Result<Self> {
        if g.scanout.is_none() {
            return Err("external RGBA8 AHB unavailable".into());
        }
        let peer = presenter::Peer::connect(pid, w, h)?;
        let mut slots = Vec::with_capacity(peer.credits() + 1);
        for _ in 0..=peer.credits() {
            slots.push(OutputSlot {
                target: unsafe { Target::new(g, w, h, false)? },
                state: SlotState::Free(None),
                last_frame: 0,
                pending_classic: None,
                #[cfg(feature = "yattee-scroll")]
                pending_scroll: None,
            });
        }
        eprintln!(
            "IWM2 AHB negotiated: guest={pid} RGBA8 {w}x{h} stride={} buffers={}",
            slots[0].target.desc.stride,
            slots.len()
        );
        let classic = ClassicRun::from_env(&g.identity, peer.generation());
        Ok(Self {
            profile: profile::Profile::from_env(peer.generation(), &g.identity, [w, h]),
            peer,
            classic,
            #[cfg(feature = "yattee-scroll")]
            scroll: None,
            slots,
            last_slot: None,
            last: 0,
            pid,
        })
    }
    /// See `presenter::DisplayClock`: (frames held by the presenter, latest
    /// latch ns, latch cadence ns).
    pub fn display_timing(&self) -> (u32, i64, i64) {
        self.peer.display_timing()
    }
    pub fn has_in_flight_gpu(&self) -> bool {
        self.slots.iter().any(|s| s.target.in_flight)
    }
    pub fn last_submitted_frame(&self) -> u64 {
        self.last
    }
    /// Highest frame number guaranteed to have completed GPU execution across all slots.
    pub fn completed_gpu_frame(&self) -> u64 {
        self.slots
            .iter()
            .filter(|s| s.target.in_flight)
            .map(|s| s.last_frame)
            .min()
            .map_or(self.last, |min_in_flight| min_in_flight.saturating_sub(1))
    }
    /// Non-blocking poll of all in-flight slots; emits receipts for any signaled slot
    /// and returns the updated `completed_gpu_frame` watermark.
    pub fn poll_completed_gpu(&mut self) -> Result<u64> {
        for slot in &mut self.slots {
            if slot.target.in_flight && unsafe { slot.target.poll_gpu()? } {
                slot.emit_receipts();
            }
        }
        Ok(self.completed_gpu_frame())
    }
    /// Wait for all in-flight scanout GPU fences and emit any deferred receipt lines
    /// ONLY after their exact submission's GPU fence has signaled.
    pub fn flush_pending_gpu(&mut self) -> Result<()> {
        self.wait_all_gpu()
    }
    /// Drain scanout GPU fences for explicit sync (op 8), idle tick, or teardown (op 16).
    pub fn wait_all_gpu(&mut self) -> Result<()> {
        for slot in &mut self.slots {
            unsafe {
                slot.target.wait_gpu()?;
            }
            slot.emit_receipts();
        }
        Ok(())
    }
    #[cfg(feature = "yattee-scroll")]
    pub(crate) fn record_scroll_receipt(&mut self, line: String) {
        if let Some(i) = self.last_slot {
            if self.slots[i].target.in_flight {
                self.slots[i].pending_scroll = Some(line);
                return;
            }
        }
        eprintln!("{line}");
    }
    pub fn matches(&self, pid: u32, w: u32, h: u32) -> bool {
        self.pid == pid
            && self.slots[0].target.desc.width == w
            && self.slots[0].target.desc.height == h
    }
    #[cfg(feature = "yattee-scroll")]
    pub(crate) fn arm_scroll(&mut self, gpu: &Gpu, socket: &std::path::Path, tag: &[u8; 16]) {
        self.scroll = crate::scroll_revision::ScrollRun::from_env(
            &gpu.identity,
            self.pid,
            self.peer.generation(),
            socket,
            tag,
        );
    }
    fn retire(&mut self) -> Result<u64> {
        let (completed, released, fd) = self.peer.complete()?;
        if released != 0 {
            let i = ((released - 1) % self.slots.len() as u64) as usize;
            let state = &mut self.slots[i].state;
            if !matches!(state,SlotState::Owned(id) if *id==released) {
                return Err("IWC1 release does not own this AHB slot".into());
            }
            *state = SlotState::Free(fd);
        }
        Ok(completed)
    }
    pub fn draw(
        &mut self,
        g: &Gpu,
        pass: &Pass,
        psos: &HashMap<u32, Rc<Pipeline>>,
        resources: &HashMap<u32, Resource>,
        read: bool,
    ) -> std::result::Result<Option<Snapshot>, FrameError> {
        let (witness, _, _) = self.submit(g, Content::Metal(pass, psos, resources), read, false)?;
        Ok(witness)
    }
    pub fn layers(
        &mut self,
        g: &Gpu,
        painter: &scene::Painter,
        frame: &scene::Frame,
        body: &[u8],
        resources: &HashMap<u32, Resource>,
        measure_stage: bool,
    ) -> std::result::Result<(CompletedFrame, SubmitTiming), FrameError> {
        use ioswine_backdrop::scene::Paint;
        let (_, completed, stage_us) =
            self.submit(g, Content::Layers(painter, frame), false, measure_stage)?;
        if let Some(run) = &mut self.classic {
            let marker = run.completed(body, completed, |wanted| {
                let (view, extent) = match resources.get(&wanted)?.object {
                    Sampled::Image(view, extent) => (view, extent),
                    Sampled::Sampler(_) | Sampled::Resident(_) => return None,
                };
                let mut foreground = frame
                    .paint
                    .iter()
                    .skip_while(|paint| !matches!(paint, Paint::Backdrop(_)));
                let drawn = foreground.any(|paint| {
                    matches!(paint, Paint::Image(_, _, id, image) if *id == wanted && *image == view)
                });
                drawn.then_some(extent)
            });
            if let Some(line) = marker {
                if let Some(i) = self.last_slot {
                    if self.slots[i].target.in_flight {
                        self.slots[i].pending_classic = Some(line);
                    } else {
                        eprintln!("{line}");
                    }
                } else {
                    eprintln!("{line}");
                }
            }
        }
        Ok((completed, stage_us))
    }
    fn submit(
        &mut self,
        g: &Gpu,
        content: Content<'_>,
        read: bool,
        measure_stage: bool,
    ) -> std::result::Result<(Option<Snapshot>, CompletedFrame, SubmitTiming), FrameError> {
        // No clock reads in the default path. Do not add a wait or change credits to measure them.
        let measuring = self.profile.is_some();
        let timing = measuring || measure_stage;
        let mark = || measuring.then(std::time::Instant::now);
        let stage_mark = || timing.then(std::time::Instant::now);
        let frame = self
            .last
            .checked_add(1)
            .ok_or_else(|| FrameError::Broken("scanout frame overflow".into()))?;
        let i = ((frame - 1) % self.slots.len() as u64) as usize;
        self.slots[i]
            .target
            .validate(content)
            .map_err(FrameError::Rejected)?;
        let entry = stage_mark();
        // Non-blocking poll of any other in-flight slots so completed receipts emit
        // and the GPU completion watermark advances without stalling CPU(N+1) behind GPU(N).
        self.poll_completed_gpu()?;
        let prev_gpu_done = stage_mark();
        let mut previous = 0;
        if self.peer.outstanding() >= self.peer.credits() {
            previous = self.retire()?;
        }
        let retired = stage_mark();
        let slot_entry = &mut self.slots[i];
        if !matches!(slot_entry.state, SlotState::Free(_)) {
            return Err(FrameError::Broken(
                "attempt to overwrite an unreleased AHB slot".into(),
            ));
        }
        // Wait ONLY on this slot's own fence (Frame N-2, already retired in steady state).
        unsafe { slot_entry.target.wait_gpu()? };
        slot_entry.emit_receipts();
        let OutputSlot {
            target: slot,
            state,
            last_frame,
            ..
        } = slot_entry;
        let SlotState::Free(release) = state else {
            unreachable!()
        };
        let acquired = measure_stage.then(std::time::Instant::now);
        // Recording only touches this retired slot. No release FD, uploads or frame
        // number are consumed until all draw, resource and scratch checks succeed.
        unsafe { slot.record(g, content, read) }.map_err(|e| {
            // A failed descriptor build can leave partial objects outside the cache.
            slot.bindings = Default::default();
            slot.temps.clear();
            slot.binding_objects = Scope::new(&g.device);
            FrameError::recording(e)
        })?;
        let fd = unsafe { slot.submit_recorded(g, release.take())? };
        let recorded = stage_mark();
        let submit_ns = self.peer.timeline.is_some().then(timeline::mono_ns);
        let stage_us = if measure_stage {
            let marks = [entry, prev_gpu_done, retired, acquired, recorded]
                .map(|t| t.expect("stage profiling enabled"));
            SubmitTiming::scanout(marks, previous != 0)
        } else {
            SubmitTiming::default()
        };
        let sent = self
            .peer
            .submit(g.scanout.as_ref().unwrap(), slot, fd.as_ref(), frame)?;
        let sent_at = mark();
        self.peer.sent(sent.frame)?;
        if let (Some(t), Some(submit_ns)) = (&mut self.peer.timeline, submit_ns) {
            let gpu = fd.as_ref().and_then(|f| f.try_clone().ok());
            t.sent(frame, submit_ns, timeline::mono_ns(), gpu);
        }
        *state = SlotState::Owned(frame);
        *last_frame = frame;
        self.last_slot = Some(i);
        self.last = frame;
        if frame == 1 || frame % 120 == 0 {
            eprintln!(
                "AHB submitted frame={frame} draws={} cpu_readback={} acquire_fd={}",
                content.draws(),
                read,
                fd.is_some()
            );
        }
        // In 2-credit pipelined scanout without CPU readback, SurfaceFlinger already
        // owns this submission's Vulkan acquire sync_file FD. Overlap GPU execution
        // with the guest's next CPU turn and wait on this slot's fence only when this
        // slot is recycled (or on idle timeout, sync, or drop).
        let waiting = mark();
        // A Metal command-buffer reply still promises GPU completion even when
        // no readback was requested. Only the CA scene reply acknowledges enqueue.
        let witness = if let (Content::Layers(..), false, true) =
            (content, read, self.peer.credits() >= 2)
        {
            None
        } else {
            unsafe {
                self.slots[i].target.wait_gpu()?;
            }
            self.slots[i].emit_receipts();
            self.slots[i].target.witness.take()
        };
        if let Some(profile) = &mut self.profile {
            let times = [entry, prev_gpu_done, retired, recorded, sent_at, waiting]
                .map(|t| t.expect("profiling enabled"));
            let path = match content {
                Content::Metal(..) | Content::Resident(..) => 'M',
                Content::Layers(..) => 'L',
            };
            profile.record(
                sent.frame,
                previous,
                path,
                read,
                times,
                std::time::Instant::now(),
            );
        }
        Ok((witness, sent, stage_us))
    }
    pub fn finish(&mut self) -> Result<()> {
        self.wait_all_gpu()?;
        // At most two outstanding FRAME replies, then one DRAIN; the peer
        // socket has a finite receive timeout. Never recycle on error/timeout.
        while self.peer.outstanding() != 0 {
            self.retire()?;
        }
        self.peer.drain()?;
        if let Some(profile) = &mut self.profile {
            profile.flush("drain");
        }
        Ok(())
    }
}
impl Drop for Output {
    fn drop(&mut self) {
        let _ = self.flush_pending_gpu();
    }
}
pub fn peer_pid(stream: &std::os::unix::net::UnixStream) -> Option<u32> {
    unsafe {
        let mut cred: libc::ucred = std::mem::zeroed();
        let mut size = std::mem::size_of_val(&cred) as libc::socklen_t;
        let rc = libc::getsockopt(
            stream.as_raw_fd(),
            libc::SOL_SOCKET,
            libc::SO_PEERCRED,
            (&mut cred as *mut libc::ucred).cast(),
            &mut size,
        );
        (rc == 0 && size as usize == std::mem::size_of_val(&cred) && cred.pid > 0)
            .then_some(cred.pid as u32)
    }
}
