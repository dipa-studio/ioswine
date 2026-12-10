use super::*;
use crate::{wire087::DrawState, Cursor};
use metal2vulkan::metal::vertex::vk_vertex_format;

#[derive(Default)]
pub(crate) struct VertexInput {
    mask: u32,
    attributes: Vec<vk::VertexInputAttributeDescription>,
    bindings: Vec<vk::VertexInputBindingDescription>,
    streams: Vec<Stream>,
    divisors: Vec<vk::VertexInputBindingDivisorDescriptionKHR>,
}

struct Stream {
    layout: [u32; 3], // original Metal stride, step function, step rate
    alignment: u32,
    end: u32, // byte after the last attribute in a record
}

impl Gpu {
    pub(crate) fn vertex_input(&self, c: &mut Cursor) -> Result<VertexInput> {
        let mut input = VertexInput::default();
        if c.0.is_empty() {
            return Ok(input);
        }
        let count = c.u()?;
        if count > self.limits.max_vertex_input_attributes.min(31) {
            return Err("too many vertex attributes".into());
        }
        for _ in 0..count {
            let [loc, metal, offset, slot, stride, step, rate] = c.words()?;
            if loc >= self.limits.max_vertex_input_attributes.min(31)
                || input.mask & (1 << loc) != 0
                || slot >= self.limits.max_vertex_input_bindings.min(31)
                || offset > self.limits.max_vertex_input_attribute_offset
                || stride > self.limits.max_vertex_input_binding_stride
            {
                return Err("invalid vertex attribute location, binding, offset or stride".into());
            }
            let format = vk_vertex_format(metal.try_into()?)?;
            let block = format.block().ok_or("unknown vertex format size")?;
            let alignment = block
                .vertex_alignment()
                .ok_or("unknown vertex format alignment")?;
            let format = format.into();
            let props = unsafe {
                self._instance
                    .0
                    .get_physical_device_format_properties(self.physical, format)
            };
            if !props
                .buffer_features
                .contains(vk::FormatFeatureFlags::VERTEX_BUFFER)
                || offset % alignment != 0
                || (step != 0 && stride % alignment != 0)
            {
                return Err("unsupported or misaligned vertex format".into());
            }
            let input_rate = match step {
                0 | 1 => vk::VertexInputRate::VERTEX,
                2 if (1..=self.divisor_limit).contains(&rate) => vk::VertexInputRate::INSTANCE,
                _ => return Err("unsupported vertex step function or divisor".into()),
            };
            let end = offset
                .checked_add(block.size)
                .ok_or("vertex attribute extent overflow")?;
            if let Some(i) = input.bindings.iter().position(|b| b.binding == slot) {
                let stream = &mut input.streams[i];
                if stream.layout != [stride, step, rate] {
                    return Err("conflicting vertex buffer layouts".into());
                }
                stream.end = stream.end.max(end);
                stream.alignment = stream.alignment.max(alignment);
            } else {
                input.streams.push(Stream {
                    layout: [stride, step, rate],
                    alignment,
                    end,
                });
                input.bindings.push(vk::VertexInputBindingDescription {
                    binding: slot,
                    stride: if step == 0 { 0 } else { stride },
                    input_rate,
                });
                if step == 2 && rate > 1 {
                    input
                        .divisors
                        .push(vk::VertexInputBindingDivisorDescriptionKHR {
                            binding: slot,
                            divisor: rate,
                        });
                }
            }
            input.mask |= 1 << loc;
            input.attributes.push(vk::VertexInputAttributeDescription {
                location: loc,
                binding: slot,
                format,
                offset,
            });
        }
        Ok(input)
    }
}

impl VertexInput {
    pub(super) fn validate(&self, program: &Program) -> Result<()> {
        if program.vertex_locations == 0 {
            return Ok(());
        }
        if program.vertex_locations & !self.mask != 0 {
            return Err("missing vertex descriptor for shader input".into());
        }
        let vertex = program
            .modules
            .iter()
            .find(|m| m.stage == crate::Stage::Vertex)
            .ok_or("missing vertex shader")?;
        for (loc, ty) in vertex.vertex_types()? {
            let attr = self
                .attributes
                .iter()
                .find(|a| a.location == loc)
                .ok_or("missing vertex input location")?;
            if metal2vulkan::vk::Format::from(attr.format).numeric_type() != Some(ty) {
                return Err(
                    format!("vertex format does not supply {ty:?} at location {loc}").into(),
                );
            }
        }
        Ok(())
    }

    pub(super) fn state<'a>(
        &'a self,
        divisors: &'a mut vk::PipelineVertexInputDivisorStateCreateInfoKHR<'a>,
    ) -> vk::PipelineVertexInputStateCreateInfo<'a> {
        let state = vk::PipelineVertexInputStateCreateInfo::default()
            .vertex_attribute_descriptions(&self.attributes)
            .vertex_binding_descriptions(&self.bindings);
        if self.divisors.is_empty() {
            return state;
        }
        *divisors = vk::PipelineVertexInputDivisorStateCreateInfoKHR::default()
            .vertex_binding_divisors(&self.divisors);
        state.push_next(divisors)
    }

    pub(super) unsafe fn bind(
        &self,
        gpu: &Gpu,
        scope: &mut Scope,
        cmd: vk::CommandBuffer,
        draw: &Draw,
        ext: &DrawState,
    ) -> Result<()> {
        if self.bindings.is_empty() {
            return Ok(());
        }
        // Validate the largest addressed record before recording a Vulkan fetch. The
        // decoder already checked the index byte count and non-indexed range.
        let mut last_vertex = draw.start as u64 + draw.count as u64 - 1;
        if ext.index_kind != 0 {
            last_vertex = 0;
            for bytes in ext.indices.chunks_exact((2 * ext.index_kind) as usize) {
                let index = if bytes.len() == 2 {
                    u16::from_le_bytes(bytes.try_into()?) as u32
                } else {
                    u32::from_le_bytes(bytes.try_into()?)
                };
                let vertex = i64::from(index) + i64::from(ext.base_vertex);
                last_vertex = last_vertex.max(u32::try_from(vertex)? as u64);
            }
        }
        for (binding, stream) in self.bindings.iter().zip(&self.streams) {
            let &(bytes, offset) = ext
                .streams
                .get(&binding.binding)
                .ok_or("missing vertex stream")?;
            let [_, step, rate] = stream.layout;
            let last = if step == 2 {
                if rate > 1 && ext.first_instance != 0 && !gpu.divisor_base_instance {
                    return Err("nonzero base instance unsupported with divisor".into());
                }
                u64::from(ext.first_instance) + u64::from((ext.instances - 1) / rate)
            } else {
                last_vertex
            };
            let end = last * u64::from(binding.stride) + u64::from(stream.end) + u64::from(offset);
            if offset % stream.alignment != 0 || end > bytes.len() as u64 {
                return Err("vertex fetch outside bound buffer or misaligned".into());
            }
            let buffer = gpu.buffer(
                scope,
                vk::BufferUsageFlags::VERTEX_BUFFER,
                bytes.len(),
                Some(bytes),
            )?;
            gpu.device.cmd_bind_vertex_buffers(
                cmd,
                binding.binding,
                &[buffer.h],
                &[u64::from(offset)],
            );
        }
        Ok(())
    }
}
