use crate::{shaders::Program, Draw, Pass, Result};
use ash::{vk, Device, Instance};
use metal2vulkan::device::{
    ApiVersion, Device as Compiler, DeviceDescription, DevicePolicy, EnableSet,
};
use metal2vulkan::{metal::state, pipeline::ColorAttachmentDescriptor};
use std::ffi::CStr;
use std::{collections::HashMap, rc::Rc};
pub(crate) mod compute;
mod images087;
pub use images087::canonical;
pub(crate) mod pipeline;
mod pipeline_cache;
#[cfg(any(test, target_os = "android"))]
mod present087;
mod render087;
#[cfg(target_os = "android")]
pub mod scanout;
pub mod scene;
mod upload;

const FORMAT: vk::Format = vk::Format::B8G8R8A8_UNORM;
const COLOR: vk::ImageLayout = vk::ImageLayout::COLOR_ATTACHMENT_OPTIMAL;
const SRC: vk::ImageLayout = vk::ImageLayout::TRANSFER_SRC_OPTIMAL;
const DST: vk::ImageLayout = vk::ImageLayout::TRANSFER_DST_OPTIMAL;
const U: vk::ImageLayout = vk::ImageLayout::UNDEFINED;
const GRAPHICS: vk::PipelineBindPoint = vk::PipelineBindPoint::GRAPHICS;
type Destructor = Box<dyn FnOnce(&Device)>;
pub enum Sampled {
    Resident(images087::Image087),
    Image(vk::ImageView, [u32; 2]),
    Sampler(vk::Sampler),
}
pub struct Resource {
    object: Sampled,
    pub bytes: usize,
    image: Option<vk::Image>,
    _resources: Rc<Scope>,
}
struct Scope {
    device: Device,
    cleanup: Vec<Destructor>,
}
impl Scope {
    fn new(device: &Device) -> Self {
        Self {
            device: device.clone(),
            cleanup: vec![],
        }
    }
    fn own(&mut self, f: impl FnOnce(&Device) + 'static) {
        self.cleanup.push(Box::new(f));
    }
    // Drop the just-created image/buffer before freeing or recycling its memory.
    fn own_memory(&mut self, f: impl FnOnce(&Device) + 'static) {
        self.cleanup.insert(self.cleanup.len() - 1, Box::new(f));
    }
    fn clear(&mut self) {
        while let Some(f) = self.cleanup.pop() {
            f(&self.device)
        }
    }
}
impl Drop for Scope {
    fn drop(&mut self) {
        self.clear();
    }
}
struct InstanceOwner(Instance);
impl Drop for InstanceOwner {
    fn drop(&mut self) {
        unsafe { self.0.destroy_instance(None) }
    }
}
pub struct Gpu {
    pub(crate) scalar: ScalarFeatures,
    divisor_limit: u32,
    divisor_base_instance: bool,
    device: Device,
    pipelines: pipeline_cache::PipelineCache,
    uploads: std::cell::RefCell<upload::Uploads>,
    queue: vk::Queue,
    family: u32,
    mem: vk::PhysicalDeviceMemoryProperties,
    limits: vk::PhysicalDeviceLimits,
    physical: vk::PhysicalDevice,
    line_fill: bool,
    format_roles: std::cell::OnceCell<[[u32; 2]; 11]>,
    pub(crate) scene_capable: bool,
    compute_queue: bool,
    subgroup_size: u32,
    pub compiler: Compiler,
    pub cache: crate::cache::Cache,
    pub identity: String,
    #[cfg(target_os = "android")]
    pub scanout: Option<scanout::Api>,
    _instance: InstanceOwner,
    _driver: crate::driver::Driver,
}
#[derive(Default)]
pub(crate) struct ScalarFeatures {
    pub float16: bool,
    pub int8: bool,
    pub int16: bool,
    pub preserve16: bool,
    pub storage8: bool,
    pub uniform8: bool,
    pub storage16: bool,
    pub uniform16: bool,
    pub io16: bool,
    pub storage_read: bool,
    pub storage_write: bool,
}
impl Drop for Gpu {
    fn drop(&mut self) {
        unsafe {
            let _ = self.device.device_wait_idle();
            drop(std::mem::take(self.uploads.get_mut()));
            self.flush_pipeline_cache();
            self.device
                .destroy_pipeline_cache(self.pipelines.handle, None);
            self.device.destroy_device(None)
        }
    }
}
pub struct Pipeline {
    pub key: crate::cache::Key,
    program: Program,
    sets: Vec<vk::DescriptorSetLayout>,
    layout: vk::PipelineLayout,
    primitives: Vec<[vk::Pipeline; 4]>,
    targets: Option<crate::wire087::Targets>,
    modules: Vec<vk::ShaderModule>,
    /// Metal color format and blend state per slot (format 0 = unused).
    colors: [u32; 8],
    blends: [vk::PipelineColorBlendAttachmentState; 8],
    variants: std::cell::RefCell<HashMap<render087::VariantKey, Rc<render087::Variant>>>,
    _resources: Scope,
}
#[derive(Clone, Copy)]
struct Buffer {
    h: vk::Buffer,
    mem: vk::DeviceMemory,
    n: u64,
    coherent: bool,
}
// A scanout slot can keep the last draw bindings until it returns from the
// consumer. The command still records fresh viewport/scissor and vertex count.
#[derive(Default)]
struct DrawBindingCache {
    entries: Vec<(crate::cache::Key, Vec<vk::DescriptorSet>)>,
    bytes: usize,
}
fn binding_key(draw: &Draw) -> crate::cache::Key {
    use sha2::{Digest, Sha256};
    let mut h = Sha256::new();
    h.update(draw.pso.to_le_bytes());
    let mut buffers: Vec<_> = draw.bindings.iter().collect();
    buffers.sort_unstable_by_key(|(k, _)| (k.0 as u32, k.1));
    for (slot, bytes) in buffers {
        h.update((slot.0 as u32).to_le_bytes());
        h.update(slot.1.to_le_bytes());
        h.update((bytes.len() as u64).to_le_bytes());
        h.update(bytes);
    }
    for (kind, map) in [(3u32, &draw.textures), (4, &draw.samplers)] {
        let mut handles: Vec<_> = map.iter().collect();
        handles.sort_unstable_by_key(|(slot, _)| **slot);
        for (slot, id) in handles {
            h.update(kind.to_le_bytes());
            h.update(slot.to_le_bytes());
            h.update(id.to_le_bytes());
        }
    }
    h.finalize().into()
}
impl Gpu {
    pub fn open() -> Result<Self> {
        Self::open_with_scanout(std::env::var_os("IOSWINE_METAL_SCANOUT").is_some_and(|v| v == "1"))
    }
    pub fn open_with_scanout(_scanout: bool) -> Result<Self> {
        unsafe {
            let library = crate::driver::Driver::open()?;
            let entry = &library.entry;
            let app = vk::ApplicationInfo::default().api_version(vk::API_VERSION_1_2);
            let inst = InstanceOwner(entry.create_instance(
                &vk::InstanceCreateInfo::default().application_info(&app),
                None,
            )?);
            let i = &inst.0;
            for p in i.enumerate_physical_devices()? {
                let prop = i.get_physical_device_properties(p);
                if prop.api_version < vk::API_VERSION_1_2 {
                    continue;
                }
                let families = i.get_physical_device_queue_family_properties(p);
                let Some(family) = families.iter().position(|q| {
                    q.queue_count > 0 && q.queue_flags.contains(vk::QueueFlags::GRAPHICS)
                }) else {
                    continue;
                };
                let mut features = vk::PhysicalDeviceVulkan12Features::default();
                let available = i.enumerate_device_extension_properties(p)?;
                let has_zero_init = available.iter().any(|e| {
                    CStr::from_ptr(e.extension_name.as_ptr())
                        == ash::khr::zero_initialize_workgroup_memory::NAME
                });
                let mut zero_init =
                    vk::PhysicalDeviceZeroInitializeWorkgroupMemoryFeatures::default();
                let has_divisor = available.iter().any(|e| {
                    CStr::from_ptr(e.extension_name.as_ptr())
                        == ash::khr::vertex_attribute_divisor::NAME
                });
                let mut divisor = vk::PhysicalDeviceVertexAttributeDivisorFeaturesKHR::default();
                let mut storage = vk::PhysicalDevice16BitStorageFeatures::default();
                let mut base = vk::PhysicalDeviceFeatures2::default()
                    .push_next(&mut features)
                    .push_next(&mut storage);
                if has_divisor {
                    base = base.push_next(&mut divisor);
                }
                if has_zero_init {
                    base = base.push_next(&mut zero_init);
                }
                i.get_physical_device_features2(p, &mut base);
                let dual = base.features.dual_src_blend != 0;
                let line_fill = base.features.fill_mode_non_solid != 0;
                let full_index = base.features.full_draw_index_uint32 != 0;
                let robust_buffers = base.features.robust_buffer_access != 0;
                let int16 = base.features.shader_int16 != 0;
                let storage_read = base.features.shader_storage_image_read_without_format != 0;
                let storage_write = base.features.shader_storage_image_write_without_format != 0;
                if features.buffer_device_address == 0 {
                    continue;
                }
                let mut driver = vk::PhysicalDeviceDriverProperties::default();
                let mut subgroup = vk::PhysicalDeviceSubgroupProperties::default();
                let mut id = vk::PhysicalDeviceIDProperties::default();
                let mut float_controls = vk::PhysicalDeviceFloatControlsProperties::default();
                let mut divisor_props =
                    vk::PhysicalDeviceVertexAttributeDivisorPropertiesKHR::default();
                if has_divisor {
                    i.get_physical_device_properties2(
                        p,
                        &mut vk::PhysicalDeviceProperties2::default().push_next(&mut divisor_props),
                    );
                }
                i.get_physical_device_properties2(
                    p,
                    &mut vk::PhysicalDeviceProperties2::default()
                        .push_next(&mut driver)
                        .push_next(&mut subgroup)
                        .push_next(&mut id)
                        .push_next(&mut float_controls),
                );
                if float_controls.shader_signed_zero_inf_nan_preserve_float32 == 0 {
                    continue;
                }
                let text = |s: &[std::ffi::c_char]| {
                    CStr::from_ptr(s.as_ptr()).to_string_lossy().into_owned()
                };
                let identity = format!(
                    "{} | {} {} | {:04x}:{:04x} driver=0x{:x} Vulkan {}.{}.{}",
                    text(&prop.device_name),
                    text(&driver.driver_name),
                    text(&driver.driver_info),
                    prop.vendor_id,
                    prop.device_id,
                    prop.driver_version,
                    vk::api_version_major(prop.api_version),
                    vk::api_version_minor(prop.api_version),
                    vk::api_version_patch(prop.api_version)
                );
                let mut enables = EnableSet::new();
                let enable_zero_init =
                    has_zero_init && zero_init.shader_zero_initialize_workgroup_memory != 0;
                // Query structures have pNext links into the features2 chain.
                // Device creation must start a fresh chain (reusing the query
                // links can put the same divisor node on the list twice).
                let mut enable_workgroup_zeroing =
                    vk::PhysicalDeviceZeroInitializeWorkgroupMemoryFeatures::default()
                        .shader_zero_initialize_workgroup_memory(enable_zero_init);
                if enable_zero_init {
                    enables.extensions.insert(
                        metal2vulkan::device::VkExtension::KhrZeroInitializeWorkgroupMemory,
                    );
                    enables.features.insert(
                        metal2vulkan::device::VkFeature::ShaderZeroInitializeWorkgroupMemory,
                    );
                }
                use metal2vulkan::device::VkFeature;
                if storage_read {
                    enables
                        .features
                        .insert(VkFeature::ShaderStorageImageReadWithoutFormat);
                }
                if storage_write {
                    enables
                        .features
                        .insert(VkFeature::ShaderStorageImageWriteWithoutFormat);
                }
                if features.shader_float16 != 0 {
                    enables.features.insert(VkFeature::ShaderFloat16);
                }
                if dual {
                    enables
                        .features
                        .insert(metal2vulkan::device::VkFeature::DualSrcBlend);
                }
                let desc =
                    DeviceDescription::query(i, p, ApiVersion::V1_2)?.with_enabled(&enables)?;
                let compiler = Compiler::from_queries(desc, DevicePolicy::RESIDENT_TABLES)?;
                let mem = i.get_physical_device_memory_properties(p);
                let mut enabled = vk::PhysicalDeviceVulkan12Features::default()
                    .shader_float16(features.shader_float16 != 0)
                    .shader_int8(features.shader_int8 != 0)
                    .storage_buffer8_bit_access(features.storage_buffer8_bit_access != 0)
                    .uniform_and_storage_buffer8_bit_access(
                        features.uniform_and_storage_buffer8_bit_access != 0,
                    )
                    .buffer_device_address(true)
                    .scalar_block_layout(features.scalar_block_layout != 0)
                    .uniform_buffer_standard_layout(features.uniform_buffer_standard_layout != 0);
                let scalar = ScalarFeatures {
                    float16: enabled.shader_float16 != 0,
                    int8: enabled.shader_int8 != 0,
                    int16,
                    preserve16: float_controls.shader_signed_zero_inf_nan_preserve_float16 != 0,
                    storage8: enabled.storage_buffer8_bit_access != 0,
                    uniform8: enabled.uniform_and_storage_buffer8_bit_access != 0,
                    storage16: storage.storage_buffer16_bit_access != 0,
                    uniform16: storage.uniform_and_storage_buffer16_bit_access != 0,
                    io16: storage.storage_input_output16 != 0,
                    storage_read,
                    storage_write,
                };
                let mut narrow_storage = vk::PhysicalDevice16BitStorageFeatures::default()
                    .storage_buffer16_bit_access(scalar.storage16)
                    .uniform_and_storage_buffer16_bit_access(scalar.uniform16)
                    .storage_input_output16(scalar.io16);
                let qs = [vk::DeviceQueueCreateInfo::default()
                    .queue_family_index(family as u32)
                    .queue_priorities(&[1.0])];
                #[cfg(target_os = "android")]
                let external = _scanout && scanout::Api::supported(i, p);
                #[cfg(target_os = "android")]
                let mut extensions = if external {
                    scanout::extensions()
                        .iter()
                        .map(|n| n.as_ptr())
                        .collect::<Vec<_>>()
                } else {
                    vec![]
                };
                #[cfg(not(target_os = "android"))]
                let mut extensions = vec![];
                let enable_divisor =
                    has_divisor && divisor.vertex_attribute_instance_rate_divisor != 0;
                if enable_divisor {
                    extensions.push(ash::khr::vertex_attribute_divisor::NAME.as_ptr());
                }
                if enable_zero_init {
                    extensions.push(ash::khr::zero_initialize_workgroup_memory::NAME.as_ptr());
                }
                let device_features = vk::PhysicalDeviceFeatures::default()
                    .shader_int16(int16)
                    .shader_storage_image_read_without_format(storage_read)
                    .shader_storage_image_write_without_format(storage_write)
                    .dual_src_blend(dual)
                    .full_draw_index_uint32(full_index)
                    .robust_buffer_access(robust_buffers)
                    .fill_mode_non_solid(line_fill);
                let mut device_info = vk::DeviceCreateInfo::default()
                    .enabled_extension_names(&extensions)
                    .enabled_features(&device_features)
                    .queue_create_infos(&qs)
                    .push_next(&mut narrow_storage)
                    .push_next(&mut enabled);
                if enable_divisor {
                    divisor.p_next = std::ptr::null_mut();
                    divisor.vertex_attribute_instance_rate_zero_divisor = 0;
                    device_info = device_info.push_next(&mut divisor);
                }
                if enable_zero_init {
                    device_info = device_info.push_next(&mut enable_workgroup_zeroing);
                }
                let device = i.create_device(p, &device_info, None)?;
                let queue = device.get_device_queue(family as u32, 0);
                #[cfg(target_os = "android")]
                let scanout = if external {
                    scanout::Api::new(i, p, &device)
                        .map_err(|e| eprintln!("AHB disabled: {e}"))
                        .ok()
                } else {
                    None
                };
                let cache = crate::cache::Cache::new(
                    &id.device_uuid,
                    &prop.pipeline_cache_uuid,
                    prop.driver_version,
                );
                let pipelines =
                    pipeline_cache::PipelineCache::new(&device, &prop, &id, cache.directory());
                return Ok(Self {
                    scalar,
                    divisor_limit: if enable_divisor {
                        divisor_props.max_vertex_attrib_divisor
                    } else {
                        1
                    },
                    divisor_base_instance: divisor_props.supports_non_zero_first_instance != 0,
                    #[cfg(target_os = "android")]
                    scanout,
                    device,
                    uploads: Default::default(),
                    queue,
                    family: family as u32,
                    compute_queue: families[family]
                        .queue_flags
                        .contains(vk::QueueFlags::COMPUTE),
                    subgroup_size: subgroup.subgroup_size.max(1),
                    scene_capable: families[family]
                        .queue_flags
                        .contains(vk::QueueFlags::COMPUTE)
                        && i.get_physical_device_format_properties(p, vk::Format::R8G8B8A8_UNORM)
                            .optimal_tiling_features
                            .contains(
                                vk::FormatFeatureFlags::STORAGE_IMAGE
                                    | vk::FormatFeatureFlags::SAMPLED_IMAGE_FILTER_LINEAR
                                    | vk::FormatFeatureFlags::COLOR_ATTACHMENT_BLEND,
                            ),
                    mem,
                    limits: prop.limits,
                    physical: p,
                    line_fill,
                    format_roles: Default::default(),
                    compiler,
                    cache,
                    pipelines,
                    identity,
                    _instance: inst,
                    _driver: library,
                });
            }
            Err(
                "no Vulkan 1.2 graphics queue with bufferDeviceAddress and Float32 signed-zero preservation"
                    .into(),
            )
        }
    }
    pub fn flush_pipeline_cache(&self) {
        unsafe { self.pipelines.flush(&self.device) }
    }
    pub fn sync(&self) -> Result<()> {
        Ok(unsafe { self.device.queue_wait_idle(self.queue) }?)
    }
    /// Make an idle device ready for the next session: the previous session's
    /// objects are already dropped; any staged copy it never submitted refers to
    /// its own images and is discarded. Fails (device unusable) on device loss.
    pub(crate) fn reset_for_reuse(&self) -> Result<()> {
        unsafe { self.device.device_wait_idle()? };
        self.uploads.borrow_mut().discard_pending();
        self.flush_pipeline_cache();
        Ok(())
    }
    unsafe fn allocate(
        &self,
        s: &mut Scope,
        req: vk::MemoryRequirements,
        host: bool,
        bda: bool,
    ) -> Result<(vk::DeviceMemory, bool)> {
        self.allocate_cached(s, req, host, bda, false)
    }
    unsafe fn allocate_cached(
        &self,
        s: &mut Scope,
        req: vk::MemoryRequirements,
        host: bool,
        bda: bool,
        readback: bool,
    ) -> Result<(vk::DeviceMemory, bool)> {
        let types = &self.mem.memory_types[..self.mem.memory_type_count as usize];
        let index = memory_type_index(types, req.memory_type_bits, host, readback)
            .ok_or("no compatible Vulkan memory type")?;
        let ty = types[index];
        let mut flags =
            vk::MemoryAllocateFlagsInfo::default().flags(vk::MemoryAllocateFlags::DEVICE_ADDRESS);
        let mut info = vk::MemoryAllocateInfo::default()
            .allocation_size(req.size)
            .memory_type_index(index as u32);
        if bda {
            info = info.push_next(&mut flags)
        }
        let mem = self.device.allocate_memory(&info, None)?;
        s.own_memory(move |d| d.free_memory(mem, None));
        Ok((
            mem,
            ty.property_flags
                .contains(vk::MemoryPropertyFlags::HOST_COHERENT),
        ))
    }
    unsafe fn buffer(
        &self,
        s: &mut Scope,
        usage: vk::BufferUsageFlags,
        n: usize,
        input: Option<&[u8]>,
    ) -> Result<Buffer> {
        // TRANSFER_DST-only buffers are GPU->CPU readbacks. Reading uncached
        // (write-combined) memory on the CPU is an order of magnitude slower.
        self.buffer_for(s, usage, n, input, usage == vk::BufferUsageFlags::TRANSFER_DST)
    }
    /// `readback` prefers HOST_CACHED memory for buffers the CPU reads after the GPU.
    unsafe fn buffer_for(
        &self,
        s: &mut Scope,
        usage: vk::BufferUsageFlags,
        n: usize,
        input: Option<&[u8]>,
        readback: bool,
    ) -> Result<Buffer> {
        let d = &self.device;
        let h = d.create_buffer(
            &vk::BufferCreateInfo::default().size(n as u64).usage(usage),
            None,
        )?;
        s.own(move |d| d.destroy_buffer(h, None));
        let (mem, coherent) = self.allocate_cached(
            s,
            d.get_buffer_memory_requirements(h),
            true,
            usage.contains(vk::BufferUsageFlags::SHADER_DEVICE_ADDRESS),
            readback,
        )?;
        d.bind_buffer_memory(h, mem, 0)?;
        if let Some(bytes) = input {
            let p = d.map_memory(mem, 0, vk::WHOLE_SIZE, vk::MemoryMapFlags::empty())?;
            std::ptr::copy_nonoverlapping(bytes.as_ptr(), p.cast(), n);
            let flush = if coherent {
                Ok(())
            } else {
                d.flush_mapped_memory_ranges(&[mapped(mem)])
            };
            d.unmap_memory(mem);
            flush?;
        }
        Ok(Buffer {
            h,
            mem,
            n: n as u64,
            coherent,
        })
    }
    unsafe fn render_pass(&self, s: &mut Scope, load: u32, store: bool) -> Result<vk::RenderPass> {
        self.color_pass(s, FORMAT, load, store, if load == 1 { DST } else { U }, SRC)
    }
    unsafe fn color_pass(
        &self,
        s: &mut Scope,
        format: vk::Format,
        load: u32,
        store: bool,
        initial: vk::ImageLayout,
        final_layout: vk::ImageLayout,
    ) -> Result<vk::RenderPass> {
        let ops = [
            vk::AttachmentLoadOp::DONT_CARE,
            vk::AttachmentLoadOp::LOAD,
            vk::AttachmentLoadOp::CLEAR,
        ];
        let a = [vk::AttachmentDescription::default()
            .format(format)
            .samples(vk::SampleCountFlags::TYPE_1)
            .load_op(ops[load as usize])
            .store_op(if store {
                vk::AttachmentStoreOp::STORE
            } else {
                vk::AttachmentStoreOp::DONT_CARE
            })
            .stencil_load_op(vk::AttachmentLoadOp::DONT_CARE)
            .stencil_store_op(vk::AttachmentStoreOp::DONT_CARE)
            .initial_layout(initial)
            .final_layout(final_layout)];
        let color = [vk::AttachmentReference::default()
            .attachment(0)
            .layout(COLOR)];
        let sub = [vk::SubpassDescription::default()
            .pipeline_bind_point(GRAPHICS)
            .color_attachments(&color)];
        let deps = [
            vk::SubpassDependency::default()
                .src_subpass(vk::SUBPASS_EXTERNAL)
                .dst_subpass(0)
                .src_stage_mask(vk::PipelineStageFlags::TRANSFER)
                .dst_stage_mask(vk::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT)
                .src_access_mask(vk::AccessFlags::TRANSFER_WRITE)
                .dst_access_mask(
                    vk::AccessFlags::COLOR_ATTACHMENT_READ
                        | vk::AccessFlags::COLOR_ATTACHMENT_WRITE,
                ),
            vk::SubpassDependency::default()
                .src_subpass(0)
                .dst_subpass(vk::SUBPASS_EXTERNAL)
                .src_stage_mask(vk::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT)
                .dst_stage_mask(vk::PipelineStageFlags::TRANSFER)
                .src_access_mask(vk::AccessFlags::COLOR_ATTACHMENT_WRITE)
                .dst_access_mask(vk::AccessFlags::TRANSFER_READ),
        ];
        let pass = self.device.create_render_pass(
            &vk::RenderPassCreateInfo::default()
                .attachments(&a)
                .subpasses(&sub)
                .dependencies(&deps),
            None,
        )?;
        s.own(move |d| d.destroy_render_pass(pass, None));
        Ok(pass)
    }
    unsafe fn image(
        &self,
        s: &mut Scope,
        extent: vk::Extent3D,
        format: vk::Format,
        usage: vk::ImageUsageFlags,
    ) -> Result<(vk::Image, vk::ImageView)> {
        let d = &self.device;
        let image = d.create_image(
            &vk::ImageCreateInfo::default()
                .image_type(vk::ImageType::TYPE_2D)
                .format(format)
                .extent(extent)
                .mip_levels(1)
                .array_layers(1)
                .samples(vk::SampleCountFlags::TYPE_1)
                .usage(usage),
            None,
        )?;
        s.own(move |d| d.destroy_image(image, None));
        if usage == vk::ImageUsageFlags::SAMPLED | vk::ImageUsageFlags::TRANSFER_DST {
            self.uploads.borrow_mut().bind_image(self, s, image)?;
        } else {
            let (mem, _) =
                self.allocate(s, d.get_image_memory_requirements(image), false, false)?;
            d.bind_image_memory(image, mem, 0)?;
        }
        let view = d.create_image_view(
            &vk::ImageViewCreateInfo::default()
                .view_type(vk::ImageViewType::TYPE_2D)
                .image(image)
                .format(format)
                .subresource_range(color_range()),
            None,
        )?;
        s.own(move |d| d.destroy_image_view(view, None));
        Ok((image, view))
    }
    unsafe fn command_buffer(&self, scope: &mut Scope) -> Result<vk::CommandBuffer> {
        let d = &self.device;
        let pool = d.create_command_pool(
            &vk::CommandPoolCreateInfo::default()
                .queue_family_index(self.family)
                .flags(vk::CommandPoolCreateFlags::RESET_COMMAND_BUFFER),
            None,
        )?;
        scope.own(move |d| d.destroy_command_pool(pool, None));
        Ok(d.allocate_command_buffers(
            &vk::CommandBufferAllocateInfo::default()
                .command_pool(pool)
                .command_buffer_count(1),
        )?[0])
    }
    unsafe fn begin(&self, scope: &mut Scope) -> Result<vk::CommandBuffer> {
        let cmd = self.command_buffer(scope)?;
        self.device.begin_command_buffer(
            cmd,
            &vk::CommandBufferBeginInfo::default()
                .flags(vk::CommandBufferUsageFlags::ONE_TIME_SUBMIT),
        )?;
        Ok(cmd)
    }
    unsafe fn finish(&self, cmd: vk::CommandBuffer, flight: &mut Scope) -> Result<()> {
        self.device.end_command_buffer(cmd)?;
        self.device.queue_submit(
            self.queue,
            &[vk::SubmitInfo::default().command_buffers(&[cmd])],
            vk::Fence::null(),
        )?;
        self.submitted_uploads(flight);
        self.sync()
    }
    pub fn texture(&self, format: u32, w: u32, h: u32, bytes: &[u8]) -> Result<Resource> {
        let format = match format {
            80 => FORMAT,
            70 => vk::Format::R8G8B8A8_UNORM,
            _ => return Err("unsupported sample format".into()),
        };
        let max = self.limits.max_image_dimension2_d.min(16384);
        if w == 0
            || h == 0
            || w > max
            || h > max
            || bytes.len() as u64 != u64::from(w) * u64::from(h) * 4
        {
            return Err("invalid texture extent or byte length".into());
        }
        let extent = vk::Extent3D {
            width: w,
            height: h,
            depth: 1,
        };
        self.with_upload_cache_retry(|| unsafe {
            let mut resident = Scope::new(&self.device);
            let (image, view) = self.image(
                &mut resident,
                extent,
                format,
                vk::ImageUsageFlags::SAMPLED | vk::ImageUsageFlags::TRANSFER_DST,
            )?;
            let resident = Rc::new(resident);
            self.uploads
                .borrow_mut()
                .stage(self, image, extent, resident.clone(), bytes)?;
            Ok(Resource {
                object: Sampled::Image(view, [w, h]),
                bytes: bytes.len(),
                image: Some(image),
                _resources: resident,
            })
        })
    }
    pub fn sampler(&self, min: u32, mag: u32, s: u32, t: u32) -> Result<Resource> {
        self.sampler_lod(
            min,
            mag,
            s,
            t,
            0,
            [0., metal2vulkan::metal::sampler::NOT_MIPMAPPED_MAX_LOD],
        )
    }
    pub fn sampler_lod(
        &self,
        min: u32,
        mag: u32,
        s: u32,
        t: u32,
        mip: u32,
        lod: [f32; 2],
    ) -> Result<Resource> {
        if mip > 2 || !lod.iter().all(|v| v.is_finite() && *v >= 0.) || lod[0] > lod[1] {
            return Err("invalid mip filter/LOD".into());
        }
        let filter = |v| -> Result<_> {
            Ok(match v {
                0 => vk::Filter::NEAREST,
                1 => vk::Filter::LINEAR,
                _ => return Err("unsupported sampler filter".into()),
            })
        };
        let address = |v| -> Result<_> {
            Ok(match v {
                0 => vk::SamplerAddressMode::CLAMP_TO_EDGE,
                2 => vk::SamplerAddressMode::REPEAT,
                3 => vk::SamplerAddressMode::MIRRORED_REPEAT,
                4 => vk::SamplerAddressMode::CLAMP_TO_BORDER,
                _ => return Err("unsupported sampler address mode".into()),
            })
        };
        let info = vk::SamplerCreateInfo::default()
            .min_filter(filter(min)?)
            .mag_filter(filter(mag)?)
            .address_mode_u(address(s)?)
            .address_mode_v(address(t)?)
            .mipmap_mode(if mip == 2 {
                vk::SamplerMipmapMode::LINEAR
            } else {
                vk::SamplerMipmapMode::NEAREST
            })
            .min_lod(if mip == 0 { 0. } else { lod[0] })
            .max_lod(if mip == 0 {
                metal2vulkan::metal::sampler::NOT_MIPMAPPED_MAX_LOD
            } else {
                lod[1]
            })
            .address_mode_w(vk::SamplerAddressMode::CLAMP_TO_EDGE);
        let mut resident = Scope::new(&self.device);
        unsafe {
            let h = self.device.create_sampler(&info, None)?;
            resident.own(move |d| d.destroy_sampler(h, None));
            Ok(Resource {
                object: Sampled::Sampler(h),
                bytes: 0,
                image: None,
                _resources: Rc::new(resident),
            })
        }
    }
    pub fn pipeline(
        &self,
        program: Program,
        colors: crate::wire087::Colors,
        key: crate::cache::Key,
        targets: Option<crate::wire087::Targets>,
    ) -> Result<Pipeline> {
        program.vertex_input.validate(&program)?;
        unsafe {
            let d = &self.device;
            let mut s = Scope::new(d);
            let mut passes = vec![];
            if targets.is_none() {
                passes.push(self.render_pass(&mut s, 2, true)?);
            }
            #[cfg(target_os = "android")]
            if targets.is_none() && self.scanout.is_some() {
                passes.push(self.color_pass(&mut s, scanout::FORMAT, 2, true, COLOR, COLOR)?);
            }
            let mut sets = vec![];
            for index in 0..program
                .bindings
                .iter()
                .map(|b| b.set + 1)
                .max()
                .unwrap_or(0)
            {
                let bindings: Vec<_> = program
                    .bindings
                    .iter()
                    .filter(|b| b.set == index)
                    .map(|b| {
                        vk::DescriptorSetLayoutBinding::default()
                            .binding(b.binding)
                            .descriptor_type(b.ty)
                            .descriptor_count(1)
                            .stage_flags(b.slots[0].0.flags())
                    })
                    .collect();
                let set = d.create_descriptor_set_layout(
                    &vk::DescriptorSetLayoutCreateInfo::default().bindings(&bindings),
                    None,
                )?;
                s.own(move |d| d.destroy_descriptor_set_layout(set, None));
                sets.push(set);
            }
            let layout = d.create_pipeline_layout(
                &vk::PipelineLayoutCreateInfo::default()
                    .set_layouts(&sets)
                    .push_constant_ranges(&program.push),
                None,
            )?;
            s.own(move |d| d.destroy_pipeline_layout(layout, None));
            let mut stages = vec![];
            let mut modules = vec![];
            for m in &program.modules {
                let shader = d.create_shader_module(
                    &vk::ShaderModuleCreateInfo::default().code(&m.words),
                    None,
                )?;
                s.own(move |d| d.destroy_shader_module(shader, None));
                modules.push(shader);
                stages.push(
                    vk::PipelineShaderStageCreateInfo::default()
                        .module(shader)
                        .name(&m.name)
                        .stage(m.stage.flags()),
                );
            }
            let vi = vk::PipelineVertexInputStateCreateInfo::default();
            let views = vk::PipelineViewportStateCreateInfo::default()
                .viewport_count(1)
                .scissor_count(1);
            let raster = vk::PipelineRasterizationStateCreateInfo::default()
                .line_width(1.)
                .cull_mode(vk::CullModeFlags::NONE);
            let ms = vk::PipelineMultisampleStateCreateInfo::default()
                .rasterization_samples(vk::SampleCountFlags::TYPE_1);
            let profile = self.compiler.profile();
            let mut formats = [0; 8];
            let mut blends = [vk::PipelineColorBlendAttachmentState::default(); 8];
            for (i, color) in colors.iter().enumerate() {
                let Some(color) = color else { continue };
                formats[i] = color.pixel_format.as_raw();
                blends[i] = blend_state(color, profile)?;
            }
            let color = [blends[0]];
            let blend = vk::PipelineColorBlendStateCreateInfo::default().attachments(&color);
            let dyns = vk::PipelineDynamicStateCreateInfo::default().dynamic_states(&[
                vk::DynamicState::VIEWPORT,
                vk::DynamicState::SCISSOR,
                vk::DynamicState::BLEND_CONSTANTS,
            ]);
            let cache = self.pipelines.handle;
            let mut primitives = vec![];
            for pass in passes.drain(..) {
                let mut bank = [vk::Pipeline::null(); 4];
                for (out, topology) in bank.iter_mut().zip([
                    vk::PrimitiveTopology::LINE_LIST,
                    vk::PrimitiveTopology::LINE_STRIP,
                    vk::PrimitiveTopology::TRIANGLE_LIST,
                    vk::PrimitiveTopology::TRIANGLE_STRIP,
                ]) {
                    let ia = vk::PipelineInputAssemblyStateCreateInfo::default().topology(topology);
                    let info = vk::GraphicsPipelineCreateInfo::default()
                        .stages(&stages)
                        .vertex_input_state(&vi)
                        .input_assembly_state(&ia)
                        .viewport_state(&views)
                        .rasterization_state(&raster)
                        .multisample_state(&ms)
                        .color_blend_state(&blend)
                        .dynamic_state(&dyns)
                        .layout(layout)
                        .render_pass(pass);
                    let pipeline = d.create_graphics_pipelines(cache, &[info], None).map_err(
                        |(partial, err)| {
                            for handle in partial {
                                d.destroy_pipeline(handle, None);
                            }
                            err
                        },
                    )?[0];
                    s.own(move |d| d.destroy_pipeline(pipeline, None));
                    *out = pipeline;
                }
                primitives.push(bank);
            }
            self.pipelines.dirty.set(true);
            Ok(Pipeline {
                key,
                program,
                sets,
                layout,
                primitives,
                modules,
                targets,
                colors: formats,
                blends,
                variants: Default::default(),
                _resources: s,
            })
        }
    }
    unsafe fn draw(
        &self,
        s: &mut Scope,
        cmd: vk::CommandBuffer,
        p: &Pipeline,
        draw: &Draw,
        resources: &HashMap<u32, Resource>,
        bank: usize,
        cache: Option<&mut DrawBindingCache>,
        variant: Option<vk::Pipeline>,
    ) -> Result<()> {
        let d = &self.device;
        let [x, y, w, h, near, far] = draw.viewport;
        let [lo, hi] = self.limits.viewport_bounds_range;
        if w > self.limits.max_viewport_dimensions[0] as f32
            || h > self.limits.max_viewport_dimensions[1] as f32
            || x < lo
            || y < lo
            || x + w > hi
            || y + h > hi
        {
            return Err("viewport exceeds Vulkan limits".into());
        }
        let view = vk::Viewport {
            x,
            y: y + h,
            width: w,
            height: -h,
            min_depth: near,
            max_depth: far,
        };
        let [x, y, w, h] = draw.scissor;
        d.cmd_set_viewport(cmd, 0, &[view]);
        d.cmd_set_blend_constants(cmd, &draw.blend_color);
        d.cmd_set_scissor(
            cmd,
            0,
            &[vk::Rect2D {
                offset: vk::Offset2D {
                    x: x as i32,
                    y: y as i32,
                },
                extent: vk::Extent2D {
                    width: w,
                    height: h,
                },
            }],
        );
        let pipeline = match variant {
            Some(pipeline) => pipeline,
            None => p
                .primitives
                .get(bank)
                .ok_or("incompatible legacy pipeline")?[(draw.primitive - 1) as usize],
        };
        d.cmd_bind_pipeline(cmd, GRAPHICS, pipeline);
        if !p.sets.is_empty() {
            let key = cache.as_ref().map(|_| binding_key(draw));
            let existing = cache
                .as_ref()
                .and_then(|c| c.entries.iter().find(|(k, _)| Some(*k) == key));
            if let Some((_, sets)) = existing {
                // A session never reuses PSO/texture/sampler handle numbers. A
                // released binding fails even if its old descriptor is cached.
                for b in &p.program.bindings {
                    if matches!(
                        b.ty,
                        vk::DescriptorType::SAMPLED_IMAGE
                            | vk::DescriptorType::COMBINED_IMAGE_SAMPLER
                    ) && !draw
                        .textures
                        .get(&b.slots[0].1)
                        .is_some_and(|id| resources.contains_key(id))
                    {
                        return Err("released sampled texture".into());
                    }
                    if matches!(
                        b.ty,
                        vk::DescriptorType::SAMPLER | vk::DescriptorType::COMBINED_IMAGE_SAMPLER
                    ) && !draw
                        .samplers
                        .get(&b.slots.last().unwrap().1)
                        .is_some_and(|id| resources.contains_key(id))
                    {
                        return Err("released sampler".into());
                    }
                }
                d.cmd_bind_descriptor_sets(cmd, GRAPHICS, p.layout, 0, sets, &[]);
            } else {
                let sets = self.bind_draw(s, p, draw, resources)?;
                d.cmd_bind_descriptor_sets(cmd, GRAPHICS, p.layout, 0, &sets, &[]);
                if let (Some(cache), Some(key)) = (cache, key) {
                    cache.entries.push((key, sets));
                    cache.bytes += draw.bindings.values().map(|b| b.len()).sum::<usize>();
                }
            }
        }
        for r in &p.program.push {
            d.cmd_push_constants(
                cmd,
                p.layout,
                r.stage_flags,
                r.offset,
                &vec![0; r.size as usize],
            );
        }
        if let Some(ext) = &draw.extended {
            d.cmd_set_stencil_reference(cmd, vk::StencilFaceFlags::FRONT, ext.refs[0]);
            d.cmd_set_stencil_reference(cmd, vk::StencilFaceFlags::BACK, ext.refs[1]);
            if draw.count != 0 && ext.instances != 0 {
                p.program.vertex_input.bind(self, s, cmd, draw, ext)?;
                if ext.index_kind != 0 {
                    let indices = self.buffer(
                        s,
                        vk::BufferUsageFlags::INDEX_BUFFER,
                        ext.indices.len(),
                        Some(ext.indices),
                    )?;
                    let ty = if ext.index_kind == 1 {
                        vk::IndexType::UINT16
                    } else {
                        vk::IndexType::UINT32
                    };
                    d.cmd_bind_index_buffer(cmd, indices.h, 0, ty);
                    d.cmd_draw_indexed(
                        cmd,
                        draw.count,
                        ext.instances,
                        0,
                        ext.base_vertex,
                        ext.first_instance,
                    );
                } else {
                    d.cmd_draw(
                        cmd,
                        draw.count,
                        ext.instances,
                        draw.start,
                        ext.first_instance,
                    );
                }
            }
        } else {
            d.cmd_draw(cmd, draw.count, 1, draw.start, 0);
        }
        Ok(())
    }
    unsafe fn bind_draw(
        &self,
        s: &mut Scope,
        p: &Pipeline,
        draw: &Draw,
        resources: &HashMap<u32, Resource>,
    ) -> Result<Vec<vk::DescriptorSet>> {
        let d = &self.device;
        let count = p.program.bindings.len() as u32;
        let sizes = [
            vk::DescriptorType::STORAGE_BUFFER,
            vk::DescriptorType::UNIFORM_BUFFER,
            vk::DescriptorType::SAMPLED_IMAGE,
            vk::DescriptorType::SAMPLER,
            vk::DescriptorType::COMBINED_IMAGE_SAMPLER,
        ]
        .map(|ty| vk::DescriptorPoolSize {
            ty,
            descriptor_count: count,
        });
        let pool = d.create_descriptor_pool(
            &vk::DescriptorPoolCreateInfo::default()
                .max_sets(p.sets.len() as u32)
                .pool_sizes(&sizes),
            None,
        )?;
        s.own(move |d| d.destroy_descriptor_pool(pool, None));
        let sets = d.allocate_descriptor_sets(
            &vk::DescriptorSetAllocateInfo::default()
                .descriptor_pool(pool)
                .set_layouts(&p.sets),
        )?;
        for b in &p.program.bindings {
            let write = vk::WriteDescriptorSet::default()
                .dst_set(sets[b.set as usize])
                .dst_binding(b.binding)
                .descriptor_type(b.ty);
            let addresses_required = b.ty == vk::DescriptorType::UNIFORM_BUFFER;
            if !addresses_required && b.ty != vk::DescriptorType::STORAGE_BUFFER {
                let mut info = vk::DescriptorImageInfo::default();
                if b.ty != vk::DescriptorType::SAMPLER {
                    let slot = &b.slots[0];
                    let textures = if slot.0 == crate::Stage::Vertex {
                        &draw
                            .extended
                            .as_ref()
                            .ok_or("missing vertex texture")?
                            .textures
                    } else {
                        &draw.textures
                    };
                    let id = textures.get(&slot.1).ok_or("missing texture")?;
                    let (view, layout) = match resources.get(id).map(|r| &r.object) {
                        Some(Sampled::Image(view, extent)) if !b.arrayed => {
                            debug_assert!(!extent.contains(&0));
                            (*view, vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL)
                        }
                        Some(Sampled::Resident(i)) if draw.extended.is_some() => (
                            (if b.arrayed {
                                i.sampled_array
                            } else {
                                i.sampled
                            })
                            .ok_or("image has no matching sampled view")?,
                            images087::GENERAL,
                        ),
                        _ => return Err("invalid sampled 2D texture".into()),
                    };
                    info = info.image_view(view).image_layout(layout);
                }
                if b.ty != vk::DescriptorType::SAMPLED_IMAGE {
                    let slot = b.slots.last().unwrap();
                    let samplers = if slot.0 == crate::Stage::Vertex {
                        &draw
                            .extended
                            .as_ref()
                            .ok_or("missing vertex sampler")?
                            .samplers
                    } else {
                        &draw.samplers
                    };
                    let id = samplers.get(&slot.1).ok_or("missing sampler")?;
                    let Some(Sampled::Sampler(h)) = resources.get(id).map(|r| &r.object) else {
                        return Err("invalid sampler handle".into());
                    };
                    info = info.sampler(*h);
                }
                d.update_descriptor_sets(&[write.image_info(&[info])], &[]);
                continue;
            }
            let mut addresses = vec![];
            let mut descriptor = None;
            for slot in &b.slots {
                let bytes = draw
                    .bindings
                    .get(slot)
                    .ok_or_else(|| format!("missing {:?} buffer {}", slot.0, slot.1))?;
                if (bytes.len() as u64) < b.min_bytes {
                    return Err("inline buffer shorter than reflected access window".into());
                }
                if !addresses_required
                    && bytes.len() as u64 > u64::from(self.limits.max_storage_buffer_range)
                {
                    return Err("inline storage buffer exceeds device range".into());
                }
                let mut usage = vk::BufferUsageFlags::STORAGE_BUFFER;
                if addresses_required {
                    usage |= vk::BufferUsageFlags::SHADER_DEVICE_ADDRESS
                }
                let buf = self.buffer(s, usage, bytes.len(), Some(bytes))?;
                if addresses_required {
                    addresses.extend_from_slice(
                        &d.get_buffer_device_address(
                            &vk::BufferDeviceAddressInfo::default().buffer(buf.h),
                        )
                        .to_le_bytes(),
                    );
                } else {
                    descriptor = Some(buf);
                }
            }
            let buf = if addresses_required {
                self.buffer(
                    s,
                    vk::BufferUsageFlags::UNIFORM_BUFFER,
                    addresses.len(),
                    Some(&addresses),
                )?
            } else {
                descriptor.ok_or("empty descriptor")?
            };
            let info = [vk::DescriptorBufferInfo::default()
                .buffer(buf.h)
                .range(buf.n)];
            d.update_descriptor_sets(&[write.buffer_info(&info)], &[]);
        }
        Ok(sets)
    }
    pub fn render(
        &self,
        p: &Pass,
        pipelines: &HashMap<u32, Rc<Pipeline>>,
        resources: &HashMap<u32, Resource>,
    ) -> Result<Vec<u8>> {
        unsafe {
            let d = &self.device;
            let mut s = Scope::new(d);
            let extent = vk::Extent3D {
                width: p.w,
                height: p.h,
                depth: 1,
            };
            if p.w > self.limits.max_framebuffer_width || p.h > self.limits.max_framebuffer_height {
                return Err("framebuffer exceeds device limits".into());
            }
            let area = vk::Rect2D::default().extent(vk::Extent2D {
                width: p.w,
                height: p.h,
            });
            let range = color_range();
            let copy = color_copy(extent);
            let (image, view) = self.image(
                &mut s,
                extent,
                FORMAT,
                vk::ImageUsageFlags::COLOR_ATTACHMENT
                    | vk::ImageUsageFlags::TRANSFER_SRC
                    | vk::ImageUsageFlags::TRANSFER_DST,
            )?;
            let pass = self.render_pass(&mut s, p.load, p.store)?;
            let fb = d.create_framebuffer(
                &vk::FramebufferCreateInfo::default()
                    .render_pass(pass)
                    .attachments(&[view])
                    .width(p.w)
                    .height(p.h)
                    .layers(1),
                None,
            )?;
            s.own(move |d| d.destroy_framebuffer(fb, None));
            let cmd = self.begin(&mut s)?;
            self.record_uploads(cmd)?;
            let n = p.w as usize * p.h as usize * 4;
            if p.load == 1 {
                let input =
                    self.buffer(&mut s, vk::BufferUsageFlags::TRANSFER_SRC, n, Some(p.input))?;
                let barrier = vk::ImageMemoryBarrier::default()
                    .image(image)
                    .subresource_range(range)
                    .old_layout(U)
                    .new_layout(DST)
                    .src_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
                    .dst_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
                    .dst_access_mask(vk::AccessFlags::TRANSFER_WRITE);
                d.cmd_pipeline_barrier(
                    cmd,
                    vk::PipelineStageFlags::TOP_OF_PIPE,
                    vk::PipelineStageFlags::TRANSFER,
                    vk::DependencyFlags::empty(),
                    &[],
                    &[],
                    &[barrier],
                );
                d.cmd_copy_buffer_to_image(cmd, input.h, image, DST, &[copy]);
            }
            let clears = [vk::ClearValue {
                color: vk::ClearColorValue { float32: p.clear },
            }];
            d.cmd_begin_render_pass(
                cmd,
                &vk::RenderPassBeginInfo::default()
                    .render_pass(pass)
                    .framebuffer(fb)
                    .render_area(area)
                    .clear_values(&clears),
                vk::SubpassContents::INLINE,
            );
            for draw in &p.draws {
                self.draw(
                    &mut s,
                    cmd,
                    pipelines.get(&draw.pso).ok_or("unknown pipeline")?,
                    draw,
                    resources,
                    0,
                    None,
                    None,
                )?;
            }
            d.cmd_end_render_pass(cmd);
            let output = if p.store {
                let buf = self.buffer(&mut s, vk::BufferUsageFlags::TRANSFER_DST, n, None)?;
                d.cmd_copy_image_to_buffer(cmd, image, SRC, buf.h, &[copy]);
                let barrier = vk::MemoryBarrier::default()
                    .src_access_mask(vk::AccessFlags::TRANSFER_WRITE)
                    .dst_access_mask(vk::AccessFlags::HOST_READ);
                d.cmd_pipeline_barrier(
                    cmd,
                    vk::PipelineStageFlags::TRANSFER,
                    vk::PipelineStageFlags::HOST,
                    vk::DependencyFlags::empty(),
                    &[barrier],
                    &[],
                    &[],
                );
                Some(buf)
            } else {
                None
            };
            self.finish(cmd, &mut s)?;
            eprintln!(
                "queue-wait=success BGRA8 {}x{} draws={} store={}",
                p.w,
                p.h,
                p.draws.len(),
                p.store
            );
            let Some(buf) = output else { return Ok(vec![]) };
            self.read_buffer(buf)
        }
    }
    fn read_buffer(&self, buf: Buffer) -> Result<Vec<u8>> {
        self.read_buffer_as(buf, false)
    }
    /// Read RGBA8 pixels as BGRA8, exchanging R/B while copying out of the mapping.
    fn read_buffer_bgra(&self, buf: Buffer) -> Result<Vec<u8>> {
        self.read_buffer_as(buf, true)
    }
    fn read_buffer_as(&self, buf: Buffer, swap_rb: bool) -> Result<Vec<u8>> {
        unsafe {
            let d = &self.device;
            let n = buf.n as usize;
            let mut result = Vec::new();
            result.try_reserve_exact(n)?;
            let ptr = d.map_memory(buf.mem, 0, vk::WHOLE_SIZE, vk::MemoryMapFlags::empty())?;
            let invalidate = if buf.coherent {
                Ok(())
            } else {
                d.invalidate_mapped_memory_ranges(&[mapped(buf.mem)])
            };
            if invalidate.is_ok() {
                if swap_rb {
                    swap_rb_copy(ptr.cast(), result.as_mut_ptr(), n);
                } else {
                    std::ptr::copy_nonoverlapping(ptr.cast(), result.as_mut_ptr(), n);
                }
                result.set_len(n);
            }
            d.unmap_memory(buf.mem);
            invalidate?;
            Ok(result)
        }
    }
}
/// Copy `n` bytes of four-byte pixels, exchanging bytes 0 and 2 of each; a trailing
/// partial pixel is copied unchanged.
unsafe fn swap_rb_copy(src: *const u8, dst: *mut u8, n: usize) {
    let pixels = n / 4;
    for i in 0..pixels {
        let v = u32::from_le(src.cast::<u32>().add(i).read_unaligned());
        let v = (v & 0xff00_ff00) | (v.rotate_left(16) & 0x00ff_00ff);
        dst.cast::<u32>().add(i).write_unaligned(v.to_le());
    }
    std::ptr::copy_nonoverlapping(src.add(pixels * 4), dst.add(pixels * 4), n % 4);
}
/// First compatible type; readbacks prefer HOST_CACHED and fall back to the first match.
fn blend_state(
    color: &ColorAttachmentDescriptor,
    profile: &metal2vulkan::device::DeviceProfile,
) -> Result<vk::PipelineColorBlendAttachmentState> {
    let color = color.specialized();
    Ok(vk::PipelineColorBlendAttachmentState::default()
        .blend_enable(color.blending_enabled)
        .src_color_blend_factor(state::blend_factor(color.source_rgb_blend_factor, profile)?.into())
        .dst_color_blend_factor(
            state::blend_factor(color.destination_rgb_blend_factor, profile)?.into(),
        )
        .src_alpha_blend_factor(state::blend_factor(color.source_alpha_blend_factor, profile)?.into())
        .dst_alpha_blend_factor(
            state::blend_factor(color.destination_alpha_blend_factor, profile)?.into(),
        )
        .color_blend_op(state::blend_op(color.rgb_blend_operation)?.into())
        .alpha_blend_op(state::blend_op(color.alpha_blend_operation)?.into())
        .color_write_mask(state::color_write_mask(color.write_mask)?.into()))
}
fn memory_type_index(
    types: &[vk::MemoryType],
    bits: u32,
    host: bool,
    readback: bool,
) -> Option<usize> {
    let ok = |i: usize, t: &vk::MemoryType| {
        bits & (1 << i) != 0
            && (!host
                || t.property_flags
                    .contains(vk::MemoryPropertyFlags::HOST_VISIBLE))
    };
    let cached = vk::MemoryPropertyFlags::HOST_VISIBLE | vk::MemoryPropertyFlags::HOST_CACHED;
    readback
        .then(|| {
            types
                .iter()
                .enumerate()
                .position(|(i, t)| ok(i, t) && t.property_flags.contains(cached))
        })
        .flatten()
        .or_else(|| types.iter().enumerate().position(|(i, t)| ok(i, t)))
}
fn color_range() -> vk::ImageSubresourceRange {
    vk::ImageSubresourceRange::default()
        .aspect_mask(vk::ImageAspectFlags::COLOR)
        .level_count(1)
        .layer_count(1)
}
fn color_copy(extent: vk::Extent3D) -> vk::BufferImageCopy {
    vk::BufferImageCopy::default()
        .image_extent(extent)
        .image_subresource(
            vk::ImageSubresourceLayers::default()
                .aspect_mask(vk::ImageAspectFlags::COLOR)
                .layer_count(1),
        )
}
fn mapped(mem: vk::DeviceMemory) -> vk::MappedMemoryRange<'static> {
    vk::MappedMemoryRange::default()
        .memory(mem)
        .size(vk::WHOLE_SIZE)
}

#[cfg(test)]
mod memory_type_tests {
    use super::*;
    use vk::MemoryPropertyFlags as F;

    fn ty(f: F) -> vk::MemoryType {
        vk::MemoryType {
            property_flags: f,
            heap_index: 0,
        }
    }

    #[test]
    fn swap_rb_copy_matches_copy_then_swap() {
        for n in [0usize, 3, 4, 7, 8, 4 * 37 + 2] {
            let src: Vec<u8> = (0..n).map(|i| (i * 37 + 11) as u8).collect();
            let mut want = src.clone();
            for px in want.chunks_exact_mut(4) {
                px.swap(0, 2);
            }
            let mut got = vec![0xa5u8; n];
            unsafe { swap_rb_copy(src.as_ptr(), got.as_mut_ptr(), n) };
            assert_eq!(got, want, "n={n}");
        }
        let px = [0x11u8, 0x22, 0x33, 0x44, 0xff, 0x00, 0x80, 0x7f];
        let mut got = [0u8; 8];
        unsafe { swap_rb_copy(px.as_ptr(), got.as_mut_ptr(), 8) };
        assert_eq!(got, [0x33, 0x22, 0x11, 0x44, 0x80, 0x00, 0xff, 0x7f]);
    }

    #[test]
    fn readback_prefers_host_cached_like_turnip() {
        let types = [
            ty(F::DEVICE_LOCAL),
            ty(F::DEVICE_LOCAL | F::HOST_VISIBLE | F::HOST_COHERENT),
            ty(F::DEVICE_LOCAL | F::HOST_VISIBLE | F::HOST_COHERENT | F::HOST_CACHED),
        ];
        assert_eq!(memory_type_index(&types, 0b111, true, true), Some(2));
        assert_eq!(memory_type_index(&types, 0b111, true, false), Some(1));
        assert_eq!(memory_type_index(&types, 0b011, true, true), Some(1));
        assert_eq!(memory_type_index(&types, 0b111, false, false), Some(0));
        assert_eq!(memory_type_index(&types, 0b001, true, true), None);
    }
}
