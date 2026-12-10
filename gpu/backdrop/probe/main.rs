// SPDX-License-Identifier: MIT
// This executable is GPL-2.0-or-later when linked with the project's shared HAL adapter.
mod bench;
#[path = "../../metal-helper/src/driver.rs"]
mod driver;
mod evidence;
#[cfg(target_os = "android")]
#[path = "../../m2v-probe/src/hal.rs"]
mod hal;
#[path = "../src/vkutil.rs"]
mod vkutil;
use ash::{vk, Device, Instance};
use ioswine_backdrop::{transition, State, Texture};
use std::{error::Error, ffi::CStr};
use vkutil::{rect, Objects};

type Result<T> = std::result::Result<T, Box<dyn Error>>;
type Size = vk::Extent2D;
const RGBA: vk::Format = vk::Format::R8G8B8A8_UNORM;
const BGRA: vk::Format = vk::Format::B8G8R8A8_UNORM;
const COLOR_USAGE: vk::ImageUsageFlags = vk::ImageUsageFlags::from_raw(
    vk::ImageUsageFlags::COLOR_ATTACHMENT.as_raw()
        | vk::ImageUsageFlags::SAMPLED.as_raw()
        | vk::ImageUsageFlags::TRANSFER_SRC.as_raw()
        | vk::ImageUsageFlags::TRANSFER_DST.as_raw(),
);

struct InstanceOwner(Instance);
impl Drop for InstanceOwner {
    fn drop(&mut self) {
        unsafe {
            self.0.destroy_instance(None);
        }
    }
}
struct Context {
    d: Device,
    queue: vk::Queue,
    family: u32,
    memory: vk::PhysicalDeviceMemoryProperties,
    timestamp_bits: u32,
    timestamp_period: f64,
    _instance: InstanceOwner,
    _driver: driver::Driver,
}
impl Drop for Context {
    fn drop(&mut self) {
        unsafe {
            self.d.destroy_device(None);
        }
    }
}
impl Context {
    unsafe fn open() -> Result<Self> {
        let driver = driver::Driver::open()?;
        let app = vk::ApplicationInfo::default()
            .api_version(vk::API_VERSION_1_1)
            .application_name(c"ioswine classic backdrop");
        let instance = InstanceOwner(driver.entry.create_instance(
            &vk::InstanceCreateInfo::default().application_info(&app),
            None,
        )?);
        let i = &instance.0;
        for gpu in i.enumerate_physical_devices()? {
            let prop = i.get_physical_device_properties(gpu);
            let families = i.get_physical_device_queue_family_properties(gpu);
            let Some((family, q)) = families.iter().enumerate().find(|(_, q)| {
                q.queue_flags
                    .contains(vk::QueueFlags::GRAPHICS | vk::QueueFlags::COMPUTE)
                    && q.queue_count != 0
            }) else {
                continue;
            };
            let required = vk::FormatFeatureFlags::COLOR_ATTACHMENT_BLEND
                | vk::FormatFeatureFlags::SAMPLED_IMAGE_FILTER_LINEAR;
            if !i
                .get_physical_device_format_properties(gpu, RGBA)
                .optimal_tiling_features
                .contains(required | vk::FormatFeatureFlags::STORAGE_IMAGE)
                || !i
                    .get_physical_device_format_properties(gpu, BGRA)
                    .optimal_tiling_features
                    .contains(required)
            {
                continue;
            }
            let memory = i.get_physical_device_memory_properties(gpu);
            let qi = [vk::DeviceQueueCreateInfo::default()
                .queue_priorities(&[1.])
                .queue_family_index(family as u32)];
            let d = i.create_device(
                gpu,
                &vk::DeviceCreateInfo::default().queue_create_infos(&qi),
                None,
            )?;
            let queue = d.get_device_queue(family as u32, 0);
            println!("device={} vendor={:04x} driver=0x{:x} Vulkan={}.{}.{} queue={} timestamp_bits={} timestamp_period_ns={}", CStr::from_ptr(prop.device_name.as_ptr()).to_string_lossy(),prop.vendor_id,prop.driver_version,vk::api_version_major(prop.api_version),vk::api_version_minor(prop.api_version),vk::api_version_patch(prop.api_version),family,q.timestamp_valid_bits,prop.limits.timestamp_period);
            return Ok(Self {
                d,
                queue,
                family: family as u32,
                memory,
                timestamp_bits: q.timestamp_valid_bits,
                timestamp_period: prop.limits.timestamp_period as f64,
                _instance: instance,
                _driver: driver,
            });
        }
        Err("no compatible graphics+compute Vulkan device".into())
    }
    unsafe fn texture(
        &self,
        o: &mut Objects,
        area: vk::Rect2D,
        format: vk::Format,
    ) -> Result<Texture> {
        let (image, view) = o.image(&self.memory, area.extent, format, COLOR_USAGE)?;
        Ok(Texture { image, view, area })
    }
    unsafe fn commands(&self, o: &mut Objects) -> Result<(vk::CommandBuffer, vk::Fence)> {
        let pool = self.d.create_command_pool(
            &vk::CommandPoolCreateInfo::default()
                .flags(vk::CommandPoolCreateFlags::RESET_COMMAND_BUFFER)
                .queue_family_index(self.family),
            None,
        )?;
        o.own(move |d| d.destroy_command_pool(pool, None));
        let cmd = self.d.allocate_command_buffers(
            &vk::CommandBufferAllocateInfo::default()
                .command_pool(pool)
                .command_buffer_count(1),
        )?[0];
        let fence = self.d.create_fence(&vk::FenceCreateInfo::default(), None)?;
        o.own(move |d| d.destroy_fence(fence, None));
        Ok((cmd, fence))
    }
    unsafe fn begin(&self, cmd: vk::CommandBuffer) -> Result<()> {
        self.d
            .reset_command_buffer(cmd, vk::CommandBufferResetFlags::empty())?;
        self.d.begin_command_buffer(
            cmd,
            &vk::CommandBufferBeginInfo::default()
                .flags(vk::CommandBufferUsageFlags::ONE_TIME_SUBMIT),
        )?;
        Ok(())
    }
    unsafe fn submit(&self, cmd: vk::CommandBuffer, fence: vk::Fence) -> Result<()> {
        self.d.end_command_buffer(cmd)?;
        self.d.reset_fences(&[fence])?;
        self.d.queue_submit(
            self.queue,
            &[vk::SubmitInfo::default().command_buffers(&[cmd])],
            fence,
        )?;
        Ok(())
    }
    unsafe fn wait(&self, fence: vk::Fence) -> Result<()> {
        Ok(self.d.wait_for_fences(&[fence], true, u64::MAX)?)
    }
}

const fn size(width: u32, height: u32) -> Size {
    Size { width, height }
}
fn area(x: i32, y: i32, w: u32, h: u32) -> vk::Rect2D {
    vk::Rect2D {
        offset: vk::Offset2D { x, y },
        extent: size(w, h),
    }
}
fn undefined() -> State {
    State {
        layout: vk::ImageLayout::UNDEFINED,
        stage: vk::PipelineStageFlags::TOP_OF_PIPE,
        access: vk::AccessFlags::empty(),
    }
}
fn transfer_src() -> State {
    State {
        layout: vk::ImageLayout::TRANSFER_SRC_OPTIMAL,
        stage: vk::PipelineStageFlags::TRANSFER,
        access: vk::AccessFlags::TRANSFER_READ,
    }
}
fn transfer_dst() -> State {
    State {
        layout: vk::ImageLayout::TRANSFER_DST_OPTIMAL,
        stage: vk::PipelineStageFlags::TRANSFER,
        access: vk::AccessFlags::TRANSFER_WRITE,
    }
}
fn layers() -> vk::ImageSubresourceLayers {
    vk::ImageSubresourceLayers::default()
        .aspect_mask(vk::ImageAspectFlags::COLOR)
        .layer_count(1)
}

struct Art {
    pass: vk::RenderPass,
    layout: vk::PipelineLayout,
    background: vk::Pipeline,
    foreground: vk::Pipeline,
}
#[repr(C)]
struct Frame {
    size: [i32; 2],
    frame: i32,
    mode: i32,
    bar: [i32; 4],
}
impl Art {
    unsafe fn new(o: &mut Objects, format: vk::Format) -> Result<Self> {
        let pass = o.pass(format, vk::AttachmentLoadOp::LOAD)?;
        let layout = o.layout(
            &[],
            vk::ShaderStageFlags::FRAGMENT,
            std::mem::size_of::<Frame>() as u32,
        )?;
        let vs = o.module(include_bytes!(concat!(
            env!("OUT_DIR"),
            "/triangle.vert.spv"
        )))?;
        let fs = o.module(include_bytes!(concat!(env!("OUT_DIR"), "/scene.frag.spv")))?;
        let replace = vk::PipelineColorBlendAttachmentState::default()
            .color_write_mask(vk::ColorComponentFlags::RGBA);
        let over = replace
            .blend_enable(true)
            .src_color_blend_factor(vk::BlendFactor::ONE)
            .dst_color_blend_factor(vk::BlendFactor::ONE_MINUS_SRC_ALPHA)
            .src_alpha_blend_factor(vk::BlendFactor::ONE)
            .dst_alpha_blend_factor(vk::BlendFactor::ONE_MINUS_SRC_ALPHA);
        Ok(Self {
            pass,
            layout,
            background: o.graphics(layout, pass, vs, fs, replace, vk::PipelineCache::null())?,
            foreground: o.graphics(layout, pass, vs, fs, over, vk::PipelineCache::null())?,
        })
    }
    unsafe fn draw(
        &self,
        d: &Device,
        cmd: vk::CommandBuffer,
        fb: vk::Framebuffer,
        size: Size,
        region: vk::Rect2D,
        frame: i32,
        foreground: bool,
    ) {
        let render = if foreground { region } else { rect(size) };
        d.cmd_begin_render_pass(
            cmd,
            &vk::RenderPassBeginInfo::default()
                .render_pass(self.pass)
                .framebuffer(fb)
                .render_area(render),
            vk::SubpassContents::INLINE,
        );
        vkutil::viewport(d, cmd, render);
        d.cmd_bind_pipeline(
            cmd,
            vk::PipelineBindPoint::GRAPHICS,
            if foreground {
                self.foreground
            } else {
                self.background
            },
        );
        let left = region.offset.x;
        let top = region.offset.y;
        let p = Frame {
            size: [size.width as i32, size.height as i32],
            frame,
            mode: foreground as i32,
            bar: [
                left,
                top,
                left + region.extent.width as i32,
                top + region.extent.height as i32,
            ],
        };
        vkutil::push(d, cmd, self.layout, vk::ShaderStageFlags::FRAGMENT, &p);
        d.cmd_draw(cmd, 3, 1, 0, 0);
        d.cmd_end_render_pass(cmd);
    }
}

fn main() -> Result<()> {
    let args: Vec<_> = std::env::args().skip(1).collect();
    unsafe {
        match args.as_slice() {
            [mode, out] if mode == "evidence" => evidence::run(&Context::open()?, out.as_ref()),
            [mode, w, h, n] if mode == "bench" => {
                bench::run(&Context::open()?, size(w.parse()?, h.parse()?), n.parse()?, None)
            }
            [mode, w, h, n, sigma, saturation] if mode == "bench" => {
                let explicit = Some((sigma.parse()?, saturation.parse()?));
                bench::run(&Context::open()?, size(w.parse()?, h.parse()?), n.parse()?, explicit)
            }
            _ => Err("usage: backdrop-probe evidence DIRECTORY | bench WIDTH HEIGHT FRAMES [SIGMA_PX SATURATION]".into()),
        }
    }
}
