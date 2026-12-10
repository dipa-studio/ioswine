//! Bind just the interface the three fixture functions use. Any other
//! resource class, stage arrangement or push source is a refusal.
use super::{
    objects::{Buffer, Objects},
    COUNT, LOCAL,
};
use crate::Result;
use ash::vk;
use metal2vulkan::pipeline::{self as m, BindingSource, PushField, PushLoc, SpecKey, Stage};
use std::ffi::CString;

pub(super) struct Bindings {
    layout: vk::PipelineLayout,
    set: vk::DescriptorSet,
    stages: vk::ShaderStageFlags,
    push: Vec<u8>,
}

impl Bindings {
    pub fn new(
        gpu: &mut Objects,
        layout: &m::PipelineLayout,
        interface: &m::PipelineInterface,
        stage: Stage,
        slots: &[Buffer],
    ) -> Result<Self> {
        let stages = match stage {
            Stage::Vertex => vk::ShaderStageFlags::VERTEX,
            Stage::Kernel => vk::ShaderStageFlags::COMPUTE,
            _ => return Err("unexpected buffer stage".into()),
        };
        let ([set], [range]) = (layout.sets.as_slice(), layout.push_constants.as_slice()) else {
            return Err("expected one set and one push range".into());
        };
        if set.set != 0
            || set.flags.as_raw() != 0
            || set.bindings.len() != slots.len()
            || range.offset != 0
            || range.stages.as_raw() != stages.as_raw()
            || interface.needs_pointer_translation
            || interface.needs_handle_translation
        {
            return Err("unsupported translated resource interface".into());
        }
        let mut bindings = Vec::new();
        let mut infos = Vec::new();
        for b in &set.bindings {
            let BindingSource::Buffer(slot) = b.source else {
                return Err("non-buffer descriptor".into());
            };
            if slot.stage != stage
                || vk::DescriptorType::from(b.ty) != vk::DescriptorType::STORAGE_BUFFER
                || b.count != 1
                || b.flags.as_raw() != 0
                || b.stages.as_raw() != stages.as_raw()
            {
                return Err("unexpected descriptor type/count/stages".into());
            }
            let buffer = slots
                .get(slot.index as usize)
                .ok_or("unknown Metal buffer slot")?;
            bindings.push(
                vk::DescriptorSetLayoutBinding::default()
                    .binding(b.binding)
                    .descriptor_type(vk::DescriptorType::STORAGE_BUFFER)
                    .descriptor_count(1)
                    .stage_flags(stages),
            );
            infos.push(
                vk::DescriptorBufferInfo::default()
                    .buffer(buffer.handle)
                    .range(buffer.size),
            );
        }
        let mut push = vec![0; range.size as usize]; // tail word and residual bind offsets are zero
        for placement in &interface.push {
            if placement.argument_table_size != 0 {
                return Err("unexpected argument table".into());
            }
            for field in &placement.fields {
                let PushLoc::Push { offset } = field.loc else {
                    return Err("unexpected spilled field".into());
                };
                let dest = push
                    .get_mut(offset as usize..(offset + field.size) as usize)
                    .ok_or("invalid push field")?;
                match field.field {
                    PushField::SlotBindOffset(slot)
                        if slot.stage == stage
                            && (slot.index as usize) < slots.len()
                            && dest.len() == 4 =>
                    {
                        ()
                    }
                    PushField::DispatchRegion if stage == Stage::Kernel && dest.len() == 32 => {
                        dest.copy_from_slice(
                            &m::region_bytes([0; 3], [COUNT, 1, 1], [LOCAL, 1, 1])
                                .ok_or("invalid threadgroup")?,
                        );
                    }
                    _ => return Err(format!("unsupported push field {:?}", field.field).into()),
                }
            }
        }
        let d = &gpu.device;
        unsafe {
            let set_layout = d.create_descriptor_set_layout(
                &vk::DescriptorSetLayoutCreateInfo::default().bindings(&bindings),
                None,
            )?;
            gpu.sets.push(set_layout);
            let set_layouts = [set_layout];
            let ranges = [vk::PushConstantRange::default()
                .size(range.size)
                .stage_flags(stages)];
            let layout = d.create_pipeline_layout(
                &vk::PipelineLayoutCreateInfo::default()
                    .set_layouts(&set_layouts)
                    .push_constant_ranges(&ranges),
                None,
            )?;
            gpu.layouts.push(layout);
            let sizes = [vk::DescriptorPoolSize::default()
                .ty(vk::DescriptorType::STORAGE_BUFFER)
                .descriptor_count(bindings.len() as u32)];
            let pool = d.create_descriptor_pool(
                &vk::DescriptorPoolCreateInfo::default()
                    .pool_sizes(&sizes)
                    .max_sets(1),
                None,
            )?;
            gpu.pools.push(pool);
            let set = d.allocate_descriptor_sets(
                &vk::DescriptorSetAllocateInfo::default()
                    .descriptor_pool(pool)
                    .set_layouts(&set_layouts),
            )?[0];
            let writes: Vec<_> = bindings
                .iter()
                .zip(&infos)
                .map(|(b, info)| {
                    vk::WriteDescriptorSet::default()
                        .dst_set(set)
                        .dst_binding(b.binding)
                        .descriptor_type(b.descriptor_type)
                        .buffer_info(std::slice::from_ref(info))
                })
                .collect();
            d.update_descriptor_sets(&writes, &[]);
            Ok(Self {
                layout,
                set,
                stages,
                push,
            })
        }
    }

    pub fn layout(&self) -> vk::PipelineLayout {
        self.layout
    }

    pub fn record(
        &self,
        gpu: &Objects,
        cmd: vk::CommandBuffer,
        point: vk::PipelineBindPoint,
        pipeline: vk::Pipeline,
    ) {
        unsafe {
            gpu.device.cmd_bind_pipeline(cmd, point, pipeline);
            gpu.device
                .cmd_bind_descriptor_sets(cmd, point, self.layout, 0, &[self.set], &[]);
            gpu.device
                .cmd_push_constants(cmd, self.layout, self.stages, 0, &self.push);
        }
    }
}

pub(super) struct Shader {
    stage: vk::ShaderStageFlags,
    module: vk::ShaderModule,
    name: CString,
}

impl Shader {
    pub fn new(
        gpu: &mut Objects,
        module: &m::StageModule,
        expected: vk::ShaderStageFlags,
    ) -> Result<Self> {
        let stage = vk::ShaderStageFlags::from(module.stage);
        if stage != expected
            || module.stage_flags.as_raw() != 0
            || module.required_subgroup_size.is_some()
            || module.constant_blob.is_some()
        {
            return Err("unexpected shader stage requirements".into());
        }
        let mut values = vec![];
        let threadgroup = m::threadgroup_constants([LOCAL, 1, 1]);
        for c in &module.specialization.constants {
            if stage != vk::ShaderStageFlags::COMPUTE {
                return Err("unexpected graphics specialization".into());
            }
            let bits = if c.key == SpecKey::MultiRegion {
                0
            } else {
                threadgroup
                    .iter()
                    .find(|(key, _)| key == &c.key)
                    .ok_or("unsupported compute specialization")?
                    .1
            };
            values.push((c.id, bits));
        }
        let words = m::specialize(&module.spirv, &values)?;
        let name = CString::new(module.entry_point.as_str())?;
        let module = unsafe {
            gpu.device
                .create_shader_module(&vk::ShaderModuleCreateInfo::default().code(&words), None)
        }?;
        gpu.shaders.push(module);
        Ok(Self {
            stage,
            module,
            name,
        })
    }
    pub fn info(&self) -> vk::PipelineShaderStageCreateInfo<'_> {
        vk::PipelineShaderStageCreateInfo::default()
            .stage(self.stage)
            .module(self.module)
            .name(&self.name)
    }
}
