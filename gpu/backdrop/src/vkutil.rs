// SPDX-License-Identifier: MIT
// Owned handles unwind in reverse order, including when setup fails partway through.
use ash::{vk, Device};

type Cleanup = Box<dyn FnOnce(&Device) + Send + Sync>;
pub struct Objects {
    pub d: Device,
    cleanup: Vec<Cleanup>,
}
impl Drop for Objects {
    fn drop(&mut self) {
        while let Some(free) = self.cleanup.pop() {
            free(&self.d);
        }
    }
}

pub fn color_range() -> vk::ImageSubresourceRange {
    vk::ImageSubresourceRange::default()
        .aspect_mask(vk::ImageAspectFlags::COLOR)
        .level_count(1)
        .layer_count(1)
}
pub fn rect(extent: vk::Extent2D) -> vk::Rect2D {
    vk::Rect2D {
        offset: vk::Offset2D::default(),
        extent,
    }
}

impl Objects {
    pub fn new(d: &Device) -> Self {
        Self {
            d: d.clone(),
            cleanup: Vec::new(),
        }
    }
    pub fn own(&mut self, release: impl FnOnce(&Device) + Send + Sync + 'static) {
        self.cleanup.push(Box::new(release));
    }
    pub unsafe fn memory(
        &mut self,
        mem: &vk::PhysicalDeviceMemoryProperties,
        req: vk::MemoryRequirements,
        flags: vk::MemoryPropertyFlags,
    ) -> Result<vk::DeviceMemory, vk::Result> {
        let ty = (0..mem.memory_type_count)
            .find(|&i| {
                req.memory_type_bits & (1 << i) != 0
                    && mem.memory_types[i as usize].property_flags.contains(flags)
            })
            .ok_or(vk::Result::ERROR_FEATURE_NOT_PRESENT)?;
        let alloc = self.d.allocate_memory(
            &vk::MemoryAllocateInfo::default()
                .allocation_size(req.size)
                .memory_type_index(ty),
            None,
        )?;
        self.own(move |d| d.free_memory(alloc, None));
        // The previous entry owns the image/buffer. Destroy it before freeing bound memory.
        let n = self.cleanup.len();
        self.cleanup.swap(n - 2, n - 1);
        Ok(alloc)
    }
    pub unsafe fn image(
        &mut self,
        mem: &vk::PhysicalDeviceMemoryProperties,
        size: vk::Extent2D,
        format: vk::Format,
        usage: vk::ImageUsageFlags,
    ) -> Result<(vk::Image, vk::ImageView), vk::Result> {
        let extent = vk::Extent3D {
            width: size.width,
            height: size.height,
            depth: 1,
        };
        let image = self.d.create_image(
            &vk::ImageCreateInfo::default()
                .image_type(vk::ImageType::TYPE_2D)
                .format(format)
                .extent(extent)
                .mip_levels(1)
                .array_layers(1)
                .samples(vk::SampleCountFlags::TYPE_1)
                .tiling(vk::ImageTiling::OPTIMAL)
                .usage(usage),
            None,
        )?;
        self.own(move |d| d.destroy_image(image, None));
        let alloc = self.memory(
            mem,
            self.d.get_image_memory_requirements(image),
            vk::MemoryPropertyFlags::DEVICE_LOCAL,
        )?;
        self.d.bind_image_memory(image, alloc, 0)?;
        let view = self.d.create_image_view(
            &vk::ImageViewCreateInfo::default()
                .image(image)
                .view_type(vk::ImageViewType::TYPE_2D)
                .format(format)
                .subresource_range(color_range()),
            None,
        )?;
        self.own(move |d| d.destroy_image_view(view, None));
        Ok((image, view))
    }
    pub unsafe fn module(&mut self, spv: &[u8]) -> Result<vk::ShaderModule, vk::Result> {
        let code =
            ash::util::read_spv(&mut std::io::Cursor::new(spv)).expect("validated embedded SPIR-V");
        let h = self
            .d
            .create_shader_module(&vk::ShaderModuleCreateInfo::default().code(&code), None)?;
        self.own(move |d| d.destroy_shader_module(h, None));
        Ok(h)
    }
    pub unsafe fn layout(
        &mut self,
        sets: &[vk::DescriptorSetLayout],
        stage: vk::ShaderStageFlags,
        size: u32,
    ) -> Result<vk::PipelineLayout, vk::Result> {
        let push = [vk::PushConstantRange::default()
            .size(size)
            .stage_flags(stage)];
        let h = self.d.create_pipeline_layout(
            &vk::PipelineLayoutCreateInfo::default()
                .set_layouts(sets)
                .push_constant_ranges(&push),
            None,
        )?;
        self.own(move |d| d.destroy_pipeline_layout(h, None));
        Ok(h)
    }
    pub unsafe fn pass(
        &mut self,
        format: vk::Format,
        load: vk::AttachmentLoadOp,
    ) -> Result<vk::RenderPass, vk::Result> {
        let color = vk::ImageLayout::COLOR_ATTACHMENT_OPTIMAL;
        let a = [vk::AttachmentDescription::default()
            .format(format)
            .samples(vk::SampleCountFlags::TYPE_1)
            .load_op(load)
            .store_op(vk::AttachmentStoreOp::STORE)
            .stencil_load_op(vk::AttachmentLoadOp::DONT_CARE)
            .stencil_store_op(vk::AttachmentStoreOp::DONT_CARE)
            .initial_layout(color)
            .final_layout(color)];
        let refs = [vk::AttachmentReference::default()
            .attachment(0)
            .layout(color)];
        let sub = [vk::SubpassDescription::default()
            .pipeline_bind_point(vk::PipelineBindPoint::GRAPHICS)
            .color_attachments(&refs)];
        let h = self.d.create_render_pass(
            &vk::RenderPassCreateInfo::default()
                .attachments(&a)
                .subpasses(&sub),
            None,
        )?;
        self.own(move |d| d.destroy_render_pass(h, None));
        Ok(h)
    }
    pub unsafe fn framebuffer(
        &mut self,
        pass: vk::RenderPass,
        view: vk::ImageView,
        size: vk::Extent2D,
    ) -> Result<vk::Framebuffer, vk::Result> {
        let h = self.d.create_framebuffer(
            &vk::FramebufferCreateInfo::default()
                .render_pass(pass)
                .attachments(&[view])
                .width(size.width)
                .height(size.height)
                .layers(1),
            None,
        )?;
        self.own(move |d| d.destroy_framebuffer(h, None));
        Ok(h)
    }
    pub unsafe fn pipeline(
        &mut self,
        result: Result<Vec<vk::Pipeline>, (Vec<vk::Pipeline>, vk::Result)>,
    ) -> Result<vk::Pipeline, vk::Result> {
        let pipelines = result.map_err(|(partial, e)| {
            for p in partial {
                self.d.destroy_pipeline(p, None);
            }
            e
        })?;
        let h = pipelines[0];
        self.own(move |d| d.destroy_pipeline(h, None));
        Ok(h)
    }
    pub unsafe fn graphics(
        &mut self,
        layout: vk::PipelineLayout,
        pass: vk::RenderPass,
        vs: vk::ShaderModule,
        fs: vk::ShaderModule,
        blend: vk::PipelineColorBlendAttachmentState,
        cache: vk::PipelineCache,
    ) -> Result<vk::Pipeline, vk::Result> {
        let stages = [
            (vk::ShaderStageFlags::VERTEX, vs),
            (vk::ShaderStageFlags::FRAGMENT, fs),
        ]
        .map(|(stage, module)| {
            vk::PipelineShaderStageCreateInfo::default()
                .stage(stage)
                .module(module)
                .name(c"main")
        });
        let vin = vk::PipelineVertexInputStateCreateInfo::default();
        let assembly = vk::PipelineInputAssemblyStateCreateInfo::default()
            .topology(vk::PrimitiveTopology::TRIANGLE_LIST);
        let vp = vk::PipelineViewportStateCreateInfo::default()
            .viewport_count(1)
            .scissor_count(1);
        let rs = vk::PipelineRasterizationStateCreateInfo::default()
            .polygon_mode(vk::PolygonMode::FILL)
            .line_width(1.);
        let ms = vk::PipelineMultisampleStateCreateInfo::default()
            .rasterization_samples(vk::SampleCountFlags::TYPE_1);
        let attachments = [blend];
        let bs = vk::PipelineColorBlendStateCreateInfo::default().attachments(&attachments);
        let ds = vk::PipelineDynamicStateCreateInfo::default()
            .dynamic_states(&[vk::DynamicState::VIEWPORT, vk::DynamicState::SCISSOR]);
        let info = vk::GraphicsPipelineCreateInfo::default()
            .stages(&stages)
            .vertex_input_state(&vin)
            .input_assembly_state(&assembly)
            .viewport_state(&vp)
            .rasterization_state(&rs)
            .multisample_state(&ms)
            .color_blend_state(&bs)
            .dynamic_state(&ds)
            .layout(layout)
            .render_pass(pass);
        self.pipeline(self.d.create_graphics_pipelines(cache, &[info], None))
    }
}

pub unsafe fn viewport(d: &Device, cmd: vk::CommandBuffer, area: vk::Rect2D) {
    let vp = vk::Viewport {
        x: area.offset.x as f32,
        y: area.offset.y as f32,
        width: area.extent.width as f32,
        height: area.extent.height as f32,
        min_depth: 0.,
        max_depth: 1.,
    };
    d.cmd_set_viewport(cmd, 0, &[vp]);
    d.cmd_set_scissor(cmd, 0, &[area]);
}

/// `value` must be a fully initialized POD representation of the specified shader block.
pub unsafe fn push<T>(
    d: &Device,
    cmd: vk::CommandBuffer,
    layout: vk::PipelineLayout,
    stage: vk::ShaderStageFlags,
    value: &T,
) {
    let bytes =
        std::slice::from_raw_parts(std::ptr::from_ref(value).cast(), std::mem::size_of::<T>());
    d.cmd_push_constants(cmd, layout, stage, 0, bytes);
}
