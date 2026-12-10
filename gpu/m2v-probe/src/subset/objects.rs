//! One logical device and queue. Every created Vulkan object
//! is owned immediately, including when setup fails partway through.
use crate::Result;
use ash::{vk, Device};

pub(super) struct Objects {
    pub device: Device,
    pub queue: vk::Queue,
    memory: vk::PhysicalDeviceMemoryProperties,
    buffers: Vec<vk::Buffer>,
    images: Vec<vk::Image>,
    allocations: Vec<vk::DeviceMemory>,
    pub views: Vec<vk::ImageView>,
    pub passes: Vec<vk::RenderPass>,
    pub framebuffers: Vec<vk::Framebuffer>,
    pub shaders: Vec<vk::ShaderModule>,
    pub pipelines: Vec<vk::Pipeline>,
    pub layouts: Vec<vk::PipelineLayout>,
    pub sets: Vec<vk::DescriptorSetLayout>,
    pub pools: Vec<vk::DescriptorPool>,
    pub commands: Vec<vk::CommandPool>,
}

#[derive(Clone, Copy)]
pub(super) struct Buffer {
    pub handle: vk::Buffer,
    pub size: u64,
    memory: vk::DeviceMemory,
    coherent: bool,
}

impl Objects {
    pub fn new(
        instance: &ash::Instance,
        physical: vk::PhysicalDevice,
        family: u32,
    ) -> Result<Self> {
        let queues = [vk::DeviceQueueCreateInfo::default()
            .queue_family_index(family)
            .queue_priorities(&[1.0])];
        // No extensions, feature chain or pEnabledFeatures: every optional
        // feature is off, matching DeviceDescription::with_enabled(empty).
        let device = unsafe {
            instance.create_device(
                physical,
                &vk::DeviceCreateInfo::default().queue_create_infos(&queues),
                None,
            )
        }?;
        Ok(Self {
            queue: unsafe { device.get_device_queue(family, 0) },
            device,
            memory: unsafe { instance.get_physical_device_memory_properties(physical) },
            buffers: vec![],
            images: vec![],
            allocations: vec![],
            views: vec![],
            passes: vec![],
            framebuffers: vec![],
            shaders: vec![],
            pipelines: vec![],
            layouts: vec![],
            sets: vec![],
            pools: vec![],
            commands: vec![],
        })
    }

    fn allocate(
        &mut self,
        req: vk::MemoryRequirements,
        flags: vk::MemoryPropertyFlags,
    ) -> Result<(vk::DeviceMemory, bool)> {
        let (index, ty) = self.memory.memory_types[..self.memory.memory_type_count as usize]
            .iter()
            .enumerate()
            .find(|(i, ty)| {
                req.memory_type_bits & (1 << i) != 0 && ty.property_flags.contains(flags)
            })
            .ok_or_else(|| {
                format!(
                    "no compatible memory: type mask {:#x}, required flags {:#x}",
                    req.memory_type_bits,
                    flags.as_raw()
                )
            })?;
        let info = vk::MemoryAllocateInfo::default()
            .allocation_size(req.size)
            .memory_type_index(index as u32);
        let mem = unsafe { self.device.allocate_memory(&info, None) }?;
        self.allocations.push(mem);
        Ok((
            mem,
            ty.property_flags
                .contains(vk::MemoryPropertyFlags::HOST_COHERENT),
        ))
    }

    pub fn buffer(&mut self, usage: vk::BufferUsageFlags, initial: &[u8]) -> Result<Buffer> {
        let size = initial.len() as u64;
        let info = vk::BufferCreateInfo::default()
            .size(size)
            .usage(usage)
            .sharing_mode(vk::SharingMode::EXCLUSIVE);
        let handle = unsafe { self.device.create_buffer(&info, None) }?;
        self.buffers.push(handle);
        let req = unsafe { self.device.get_buffer_memory_requirements(handle) };
        let (memory, coherent) = self.allocate(req, vk::MemoryPropertyFlags::HOST_VISIBLE)?;
        unsafe {
            self.device.bind_buffer_memory(handle, memory, 0)?;
            let p =
                self.device
                    .map_memory(memory, 0, vk::WHOLE_SIZE, vk::MemoryMapFlags::empty())?;
            std::ptr::copy_nonoverlapping(initial.as_ptr(), p.cast::<u8>(), initial.len());
            let flush = if coherent {
                Ok(())
            } else {
                self.device.flush_mapped_memory_ranges(&[whole(memory)])
            };
            self.device.unmap_memory(memory);
            flush?;
        }
        Ok(Buffer {
            handle,
            size,
            memory,
            coherent,
        })
    }

    /// Only called after the host-read barrier and queue completion.
    pub fn read(&self, b: Buffer) -> Result<Vec<u8>> {
        let mut result = vec![0; b.size as usize];
        unsafe {
            let p =
                self.device
                    .map_memory(b.memory, 0, vk::WHOLE_SIZE, vk::MemoryMapFlags::empty())?;
            let invalidate = if b.coherent {
                Ok(())
            } else {
                self.device
                    .invalidate_mapped_memory_ranges(&[whole(b.memory)])
            };
            if invalidate.is_ok() {
                std::ptr::copy_nonoverlapping(p.cast::<u8>(), result.as_mut_ptr(), result.len());
            }
            self.device.unmap_memory(b.memory);
            invalidate?;
        }
        Ok(result)
    }

    pub fn image(&mut self, info: &vk::ImageCreateInfo) -> Result<vk::Image> {
        let image = unsafe { self.device.create_image(info, None) }?;
        self.images.push(image);
        let req = unsafe { self.device.get_image_memory_requirements(image) };
        let (memory, _) = self.allocate(req, vk::MemoryPropertyFlags::empty())?;
        unsafe { self.device.bind_image_memory(image, memory, 0) }?;
        Ok(image)
    }

    pub fn own_pipeline(
        &mut self,
        result: std::result::Result<Vec<vk::Pipeline>, (Vec<vk::Pipeline>, vk::Result)>,
    ) -> Result<vk::Pipeline> {
        match result {
            Ok(handles) => {
                self.pipelines.extend_from_slice(&handles);
                Ok(handles[0])
            }
            Err((partial, err)) => {
                self.pipelines.extend(partial);
                Err(err.into())
            }
        }
    }
}

fn whole(memory: vk::DeviceMemory) -> vk::MappedMemoryRange<'static> {
    vk::MappedMemoryRange::default()
        .memory(memory)
        .offset(0)
        .size(vk::WHOLE_SIZE)
}

impl Drop for Objects {
    fn drop(&mut self) {
        let d = &self.device;
        unsafe {
            let _ = d.device_wait_idle();
            for &h in &self.commands {
                d.destroy_command_pool(h, None);
            }
            for &h in &self.pipelines {
                d.destroy_pipeline(h, None);
            }
            for &h in &self.shaders {
                d.destroy_shader_module(h, None);
            }
            for &h in &self.framebuffers {
                d.destroy_framebuffer(h, None);
            }
            for &h in &self.passes {
                d.destroy_render_pass(h, None);
            }
            for &h in &self.views {
                d.destroy_image_view(h, None);
            }
            for &h in &self.pools {
                d.destroy_descriptor_pool(h, None);
            }
            for &h in &self.layouts {
                d.destroy_pipeline_layout(h, None);
            }
            for &h in &self.sets {
                d.destroy_descriptor_set_layout(h, None);
            }
            for &h in &self.images {
                d.destroy_image(h, None);
            }
            for &h in &self.buffers {
                d.destroy_buffer(h, None);
            }
            for &h in &self.allocations {
                d.free_memory(h, None);
            }
            d.destroy_device(None);
        }
    }
}
