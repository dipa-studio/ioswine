// SPDX-License-Identifier: MIT
//! Real Vulkan pixel-equality and cache-behavior integration tests for `BackdropRoiCache`
//! and `[12.0, 16.0) -> step=8` blur budget.
use ash::{vk, Device, Entry, Instance};
use ioswine_backdrop::{
    scene::{Canvas, Frame, Paint, Painter, Quad},
    transition, BackdropMaterial, Layer, Plan, State, Texture, MAT_BRIGHTNESS, MAT_LUMA_CURVE,
    MAT_SATURATE, MAX_ROI_BYTES, MAX_ROI_SLOTS,
};

const RGBA: vk::Format = vk::Format::R8G8B8A8_UNORM;

struct VkTest {
    _entry: Entry,
    instance: Instance,
    device: Device,
    queue: vk::Queue,
    pool: vk::CommandPool,
    memory: vk::PhysicalDeviceMemoryProperties,
}

impl Drop for VkTest {
    fn drop(&mut self) {
        unsafe {
            let _ = self.device.device_wait_idle();
            self.device.destroy_command_pool(self.pool, None);
            self.device.destroy_device(None);
            self.instance.destroy_instance(None);
        }
    }
}

impl VkTest {
    fn open() -> Option<Self> {
        unsafe {
            let entry = Entry::load().ok()?;
            let app = vk::ApplicationInfo::default()
                .api_version(vk::API_VERSION_1_1)
                .application_name(c"ioswine-backdrop-test");
            let instance = entry
                .create_instance(&vk::InstanceCreateInfo::default().application_info(&app), None)
                .ok()?;
            let gpus = instance.enumerate_physical_devices().ok()?;
            let required = vk::FormatFeatureFlags::COLOR_ATTACHMENT_BLEND
                | vk::FormatFeatureFlags::SAMPLED_IMAGE_FILTER_LINEAR
                | vk::FormatFeatureFlags::STORAGE_IMAGE;
            for gpu in gpus {
                let families = instance.get_physical_device_queue_family_properties(gpu);
                let Some((family, _)) = families.iter().enumerate().find(|(_, q)| {
                    q.queue_flags
                        .contains(vk::QueueFlags::GRAPHICS | vk::QueueFlags::COMPUTE)
                        && q.queue_count > 0
                }) else {
                    continue;
                };
                if !instance
                    .get_physical_device_format_properties(gpu, RGBA)
                    .optimal_tiling_features
                    .contains(required)
                {
                    continue;
                }
                let memory = instance.get_physical_device_memory_properties(gpu);
                let qi = [vk::DeviceQueueCreateInfo::default()
                    .queue_family_index(family as u32)
                    .queue_priorities(&[1.0])];
                let device = instance
                    .create_device(
                        gpu,
                        &vk::DeviceCreateInfo::default().queue_create_infos(&qi),
                        None,
                    )
                    .ok()?;
                let queue = device.get_device_queue(family as u32, 0);
                let pool = device
                    .create_command_pool(
                        &vk::CommandPoolCreateInfo::default()
                            .queue_family_index(family as u32)
                            .flags(vk::CommandPoolCreateFlags::RESET_COMMAND_BUFFER),
                        None,
                    )
                    .ok()?;
                return Some(Self {
                    _entry: entry,
                    instance,
                    device,
                    queue,
                    pool,
                    memory,
                });
            }
            instance.destroy_instance(None);
            None
        }
    }

    fn find_memory(&self, req: vk::MemoryRequirements, flags: vk::MemoryPropertyFlags) -> u32 {
        (0..self.memory.memory_type_count)
            .find(|&i| {
                req.memory_type_bits & (1 << i) != 0
                    && self.memory.memory_types[i as usize]
                        .property_flags
                        .contains(flags)
            })
            .expect("matching Vulkan memory type")
    }

    unsafe fn create_target(&self, extent: vk::Extent2D) -> Target {
        let d = &self.device;
        let image = d
            .create_image(
                &vk::ImageCreateInfo::default()
                    .image_type(vk::ImageType::TYPE_2D)
                    .format(RGBA)
                    .extent(vk::Extent3D {
                        width: extent.width,
                        height: extent.height,
                        depth: 1,
                    })
                    .mip_levels(1)
                    .array_layers(1)
                    .samples(vk::SampleCountFlags::TYPE_1)
                    .tiling(vk::ImageTiling::OPTIMAL)
                    .usage(
                        vk::ImageUsageFlags::COLOR_ATTACHMENT
                            | vk::ImageUsageFlags::SAMPLED
                            | vk::ImageUsageFlags::TRANSFER_SRC,
                    ),
                None,
            )
            .unwrap();
        let req = d.get_image_memory_requirements(image);
        let mem_ty = self.find_memory(req, vk::MemoryPropertyFlags::DEVICE_LOCAL);
        let memory = d
            .allocate_memory(
                &vk::MemoryAllocateInfo::default()
                    .allocation_size(req.size)
                    .memory_type_index(mem_ty),
                None,
            )
            .unwrap();
        d.bind_image_memory(image, memory, 0).unwrap();
        let view = d
            .create_image_view(
                &vk::ImageViewCreateInfo::default()
                    .image(image)
                    .view_type(vk::ImageViewType::TYPE_2D)
                    .format(RGBA)
                    .subresource_range(
                        vk::ImageSubresourceRange::default()
                            .aspect_mask(vk::ImageAspectFlags::COLOR)
                            .level_count(1)
                            .layer_count(1),
                    ),
                None,
            )
            .unwrap();

        let size = u64::from(extent.width) * u64::from(extent.height) * 4;
        let readback_buf = d
            .create_buffer(
                &vk::BufferCreateInfo::default()
                    .size(size)
                    .usage(vk::BufferUsageFlags::TRANSFER_DST),
                None,
            )
            .unwrap();
        let breq = d.get_buffer_memory_requirements(readback_buf);
        let bty = self.find_memory(
            breq,
            vk::MemoryPropertyFlags::HOST_VISIBLE | vk::MemoryPropertyFlags::HOST_COHERENT,
        );
        let readback_mem = d
            .allocate_memory(
                &vk::MemoryAllocateInfo::default()
                    .allocation_size(breq.size)
                    .memory_type_index(bty),
                None,
            )
            .unwrap();
        d.bind_buffer_memory(readback_buf, readback_mem, 0).unwrap();

        Target {
            d: d.clone(),
            tex: Texture {
                image,
                view,
                area: vk::Rect2D::default().extent(extent),
            },
            memory,
            readback_buf,
            readback_mem,
            byte_len: size as usize,
        }
    }

    unsafe fn render(&self, painter: &Painter, canvas: &mut Canvas, target: &Target, frame: &Frame) -> Vec<u8> {
        let d = &self.device;
        let cmd = d
            .allocate_command_buffers(
                &vk::CommandBufferAllocateInfo::default()
                    .command_pool(self.pool)
                    .level(vk::CommandBufferLevel::PRIMARY)
                    .command_buffer_count(1),
            )
            .unwrap()[0];
        let fence = d.create_fence(&vk::FenceCreateInfo::default(), None).unwrap();

        d.begin_command_buffer(
            cmd,
            &vk::CommandBufferBeginInfo::default()
                .flags(vk::CommandBufferUsageFlags::ONE_TIME_SUBMIT),
        )
        .unwrap();
        transition(
            d,
            cmd,
            target.tex.image,
            State {
                layout: vk::ImageLayout::UNDEFINED,
                stage: vk::PipelineStageFlags::TOP_OF_PIPE,
                access: vk::AccessFlags::empty(),
            },
            State::color(),
        );
        canvas.record(painter, cmd, frame).unwrap();
        transition(
            d,
            cmd,
            target.tex.image,
            State::color(),
            State {
                layout: vk::ImageLayout::TRANSFER_SRC_OPTIMAL,
                stage: vk::PipelineStageFlags::TRANSFER,
                access: vk::AccessFlags::TRANSFER_READ,
            },
        );
        let copy = vk::BufferImageCopy::default()
            .image_subresource(
                vk::ImageSubresourceLayers::default()
                    .aspect_mask(vk::ImageAspectFlags::COLOR)
                    .layer_count(1),
            )
            .image_extent(vk::Extent3D {
                width: frame.extent.width,
                height: frame.extent.height,
                depth: 1,
            });
        d.cmd_copy_image_to_buffer(
            cmd,
            target.tex.image,
            vk::ImageLayout::TRANSFER_SRC_OPTIMAL,
            target.readback_buf,
            &[copy],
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
        d.end_command_buffer(cmd).unwrap();
        d.queue_submit(
            self.queue,
            &[vk::SubmitInfo::default().command_buffers(&[cmd])],
            fence,
        )
        .unwrap();
        d.wait_for_fences(&[fence], true, u64::MAX).unwrap();

        let ptr = d
            .map_memory(
                target.readback_mem,
                0,
                target.byte_len as u64,
                vk::MemoryMapFlags::empty(),
            )
            .unwrap() as *const u8;
        let pixels = std::slice::from_raw_parts(ptr, target.byte_len).to_vec();
        d.unmap_memory(target.readback_mem);
        d.destroy_fence(fence, None);
        d.free_command_buffers(self.pool, &[cmd]);
        pixels
    }
}

struct Target {
    d: Device,
    tex: Texture,
    memory: vk::DeviceMemory,
    readback_buf: vk::Buffer,
    readback_mem: vk::DeviceMemory,
    byte_len: usize,
}

impl Drop for Target {
    fn drop(&mut self) {
        unsafe {
            self.d.destroy_buffer(self.readback_buf, None);
            self.d.free_memory(self.readback_mem, None);
            self.d.destroy_image_view(self.tex.view, None);
            self.d.destroy_image(self.tex.image, None);
            self.d.free_memory(self.memory, None);
        }
    }
}

fn solid(x: f32, y: f32, w: f32, h: f32, rgba: [f32; 4]) -> Paint {
    Paint::Solid(
        vk::Rect2D {
            offset: vk::Offset2D {
                x: x as i32,
                y: y as i32,
            },
            extent: vk::Extent2D {
                width: w as u32,
                height: h as u32,
            },
        },
        Quad {
            dst: [x, y, w, h],
            mask: [0.; 4],
            uv: [0.; 4],
            rgba,
            opacity: 1.,
            radius: 0.,
        },
    )
}

fn max_channel_diff(a: &[u8], b: &[u8]) -> u8 {
    assert_eq!(a.len(), b.len());
    a.iter()
        .zip(b.iter())
        .map(|(&x, &y)| x.abs_diff(y))
        .max()
        .unwrap_or(0)
}

#[test]
fn vulkan_static_backdrop_hit_is_pixel_identical_and_halo_aware() {
    let Some(vk) = VkTest::open() else {
        eprintln!("SKIP: no compatible Vulkan device available on host");
        return;
    };
    let extent = vk::Extent2D {
        width: 256,
        height: 256,
    };
    let full = vk::Rect2D::default().extent(extent);

    unsafe {
        let painter = Painter::new(&vk.device, vk.memory, RGBA).unwrap();
        let target0 = vk.create_target(extent);
        let target1 = vk.create_target(extent);
        let mut canvas0 = Canvas::new_rgba_transfer(&painter, target0.tex).unwrap();
        let mut canvas1 = Canvas::new_rgba_transfer(&painter, target1.tex).unwrap();

        let make_bar = || {
            Plan::with_saturation(
                extent,
                Layer {
                    bounds: [0., 0., 256., 64.],
                    clip: full,
                    sigma: 8.0, // step=4, halo ~28px -> source_rect y=[0..92]
                    corner_radius: 0.,
                    tint: [0.1, 0.1, 0.12, 0.25],
                    opacity: 1.,
                },
                1.4,
            )
            .unwrap()
            .unwrap()
        };
        let make_pill = || {
            let mat = BackdropMaterial::new(
                MAT_LUMA_CURVE | MAT_SATURATE | MAT_BRIGHTNESS,
                [0.80, 0.90, 1.10, 0.825],
                0.75,
                1.1,
                0.1,
            )
            .unwrap();
            Plan::with_backdrop_material(
                extent,
                Layer {
                    bounds: [20., 16., 236., 52.],
                    clip: full,
                    sigma: 10.0,
                    corner_radius: 12.0,
                    tint: [0.; 4],
                    opacity: 0.85,
                },
                mat,
            )
            .unwrap()
            .unwrap()
        };

        // --- 1) Repeated static frame across TWO canvases: HIT + max_diff == 0 ---
        let build_scene = |outside_y: f32, inside_halo_color: Option<[f32; 4]>, fg_color: [f32; 4]| {
            let mut paint = vec![
                solid(0., 0., 256., 256., [0.15, 0.20, 0.30, 1.]),
                solid(10., 10., 80., 50., [0.90, 0.25, 0.15, 1.]),
                solid(120., 20., 100., 60., [0.10, 0.80, 0.45, 1.]),
                solid(30., outside_y, 60., 40., [0.85, 0.75, 0.10, 1.]),
            ];
            if let Some(c) = inside_halo_color {
                // Strictly below bar draw rect (y=64), but inside ±3σ halo (y=72..84)!
                paint.push(solid(40., 72., 160., 12., c));
            }
            paint.push(Paint::Backdrop(make_bar()));
            paint.push(Paint::Backdrop(make_pill()));
            // Foreground draw painted AFTER both backdrops: must not affect their keys.
            paint.push(solid(60., 24., 40., 16., fg_color));
            Frame { extent, paint }
        };

        let frame1 = build_scene(180., None, [1., 1., 1., 1.]);
        let px1 = vk.render(&painter, &mut canvas0, &target0, &frame1);
        assert_eq!(painter.backdrop_cache_misses(), 2);
        assert_eq!(painter.backdrop_cache_hits(), 0);

        // Same scene rendered on a second Canvas (simulating AHB slot 1): 2 HITs, pixel-identical!
        let px2 = vk.render(&painter, &mut canvas1, &target1, &frame1);
        assert_eq!(painter.backdrop_cache_misses(), 2);
        assert_eq!(painter.backdrop_cache_hits(), 2);
        assert_eq!(
            max_channel_diff(&px1, &px2),
            0,
            "cached HIT frame must be byte-for-byte identical to MISS frame"
        );

        // --- 2) Move draw OUTSIDE ±3σ halo & change foreground label: STILL HITS cache! ---
        let frame_outside = build_scene(205., None, [0.2, 0.9, 0.9, 1.]);
        let px_cached_out = vk.render(&painter, &mut canvas0, &target0, &frame_outside);
        assert_eq!(painter.backdrop_cache_misses(), 2);
        assert_eq!(painter.backdrop_cache_hits(), 4);

        // Compare against a fresh uncached Painter rendering `frame_outside`: max_diff == 0!
        let ref_painter = Painter::new(&vk.device, vk.memory, RGBA).unwrap();
        let mut ref_canvas = Canvas::new_rgba_transfer(&ref_painter, target1.tex).unwrap();
        let px_ref_out = vk.render(&ref_painter, &mut ref_canvas, &target1, &frame_outside);
        assert_eq!(
            max_channel_diff(&px_cached_out, &px_ref_out),
            0,
            "cache HIT with outside-halo/foreground changes must match fresh render"
        );

        // --- 3) Add draw INSIDE ±3σ halo (outside draw_rect): INVALIDATES & matches fresh! ---
        let frame_inside = build_scene(205., Some([1.0, 0.0, 1.0, 1.0]), [0.2, 0.9, 0.9, 1.]);
        let px_cached_in = vk.render(&painter, &mut canvas0, &target0, &frame_inside);
        assert_eq!(painter.backdrop_cache_misses(), 4);
        assert_eq!(painter.backdrop_cache_hits(), 4);

        let px_ref_in = vk.render(&ref_painter, &mut ref_canvas, &target1, &frame_inside);
        assert_eq!(
            max_channel_diff(&px_cached_in, &px_ref_in),
            0,
            "invalidated halo-change render must match fresh render"
        );
        // Confirm the halo draw actually changed pixels inside the bar (y=58..64).
        let bar_slice_before = &px_cached_out[(58 * 256 * 4)..(64 * 256 * 4)];
        let bar_slice_after = &px_cached_in[(58 * 256 * 4)..(64 * 256 * 4)];
        assert!(
            max_channel_diff(bar_slice_before, bar_slice_after) > 5,
            "halo draw must visibly influence blurred bar edge"
        );

        // Verify slot and byte budget invariants.
        let stats = painter.backdrop_cache_stats();
        assert!(stats.active_slots <= MAX_ROI_SLOTS);
        assert!(stats.used_bytes <= MAX_ROI_BYTES);
    }
}

#[test]
fn vulkan_in_flight_fallback_and_recycling_stay_exact() {
    let Some(vk) = VkTest::open() else {
        eprintln!("SKIP: no compatible Vulkan device available on host");
        return;
    };
    let extent = vk::Extent2D {
        width: 128,
        height: 128,
    };
    let full = vk::Rect2D::default().extent(extent);

    unsafe {
        let painter = Painter::new(&vk.device, vk.memory, RGBA).unwrap();
        let ref_painter = Painter::new(&vk.device, vk.memory, RGBA).unwrap();
        let target0 = vk.create_target(extent);
        let target1 = vk.create_target(extent);
        let mut canvas0 = Canvas::new_rgba_transfer(&painter, target0.tex).unwrap();
        let mut ref_canvas = Canvas::new_rgba_transfer(&ref_painter, target1.tex).unwrap();

        let make_frame = |r: f32| {
            let plan = Plan::new(
                extent,
                Layer {
                    bounds: [0., 0., 128., 48.],
                    clip: full,
                    sigma: 8.0,
                    corner_radius: 0.,
                    tint: [0.; 4],
                    opacity: 1.,
                },
            )
            .unwrap()
            .unwrap();
            Frame {
                extent,
                paint: vec![
                    solid(0., 0., 128., 128., [r, 0.25, 0.75, 1.]),
                    Paint::Backdrop(plan),
                ],
            }
        };

        // Submit 6 distinct frames (frames 1..=6): frame 1..=4 fill 4 slots, frame 5 can recycle frame 1 (age 4 > 3)!
        // First, fill all 6 slots in 1 frame so all 6 are in-flight simultaneously!
        let mut paint6 = vec![solid(0., 0., 128., 128., [0.1, 0.2, 0.3, 1.])];
        for i in 0..MAX_ROI_SLOTS {
            let y0 = (i as f32) * 16.0;
            paint6.push(Paint::Backdrop(
                Plan::new(
                    extent,
                    Layer {
                        bounds: [0., y0, 128., y0 + 16.],
                        clip: full,
                        sigma: 6.0,
                        corner_radius: 0.,
                        tint: [0.; 4],
                        opacity: 1.,
                    },
                )
                .unwrap()
                .unwrap(),
            ));
        }
        let frame_fill = Frame {
            extent,
            paint: paint6,
        };
        let _ = vk.render(&painter, &mut canvas0, &target0, &frame_fill);
        assert_eq!(painter.backdrop_cache_stats().active_slots, MAX_ROI_SLOTS);
        assert_eq!(painter.backdrop_cache_stats().uncached_fallbacks, 0);

        // Frame 2: a 7th distinct backdrop must fall back to uncached (all 6 slots have age 1 <= 3),
        // AND still produce byte-exact pixels!
        let f7 = make_frame(0.9);
        let px_fb = vk.render(&painter, &mut canvas0, &target0, &f7);
        let px_ref = vk.render(&ref_painter, &mut ref_canvas, &target1, &f7);
        assert_eq!(max_channel_diff(&px_fb, &px_ref), 0);
        assert_eq!(painter.backdrop_cache_stats().uncached_fallbacks, 1);
        assert_eq!(painter.backdrop_cache_stats().evictions, 0);

        // Advance to frame 5 (frames 3, 4, 5): on frame 5, slots from frame 1 have age 4 > 3 -> evictable!
        let empty = Frame {
            extent,
            paint: vec![solid(0., 0., 128., 128., [0., 0., 0., 1.])],
        };
        let _ = vk.render(&painter, &mut canvas0, &target0, &empty); // frame 3
        let _ = vk.render(&painter, &mut canvas0, &target0, &empty); // frame 4
        let f8 = make_frame(0.5);
        let px_rec = vk.render(&painter, &mut canvas0, &target0, &f8); // frame 5
        let px_rec_ref = vk.render(&ref_painter, &mut ref_canvas, &target1, &f8);
        assert_eq!(max_channel_diff(&px_rec, &px_rec_ref), 0);
        assert!(painter.backdrop_cache_stats().evictions >= 1);
        assert!(painter.backdrop_cache_stats().active_slots <= MAX_ROI_SLOTS);
        assert!(painter.backdrop_cache_stats().used_bytes <= MAX_ROI_BYTES);
    }
}

#[test]
fn vulkan_blur_budget_sigma_12_to_16_step8_within_1_5_of_255() {
    let Some(vk) = VkTest::open() else {
        eprintln!("SKIP: no compatible Vulkan device available on host");
        return;
    };
    let extent = vk::Extent2D {
        width: 256,
        height: 256,
    };
    let full = vk::Rect2D::default().extent(extent);

    unsafe {
        let painter_ref = Painter::new(&vk.device, vk.memory, RGBA).unwrap();
        let painter_budget = Painter::new(&vk.device, vk.memory, RGBA).unwrap();
        let target0 = vk.create_target(extent);
        let target1 = vk.create_target(extent);
        let mut canvas0 = Canvas::new_rgba_transfer(&painter_ref, target0.tex).unwrap();
        let mut canvas1 = Canvas::new_rgba_transfer(&painter_budget, target1.tex).unwrap();

        for sigma in [12.0f32, 13.5, 15.0, 15.75] {
            let layer = Layer {
                bounds: [0., 0., 256., 128.],
                clip: full,
                sigma,
                corner_radius: 0.,
                tint: [0.; 4],
                opacity: 1.,
            };
            let plan_ref = Plan::with_blur_budget(extent, layer, 1.0, None, false)
                .unwrap()
                .unwrap();
            let plan_budget = Plan::with_blur_budget(extent, layer, 1.0, None, true)
                .unwrap()
                .unwrap();
            assert_eq!(plan_ref.work_extent().width > plan_budget.work_extent().width, true);

            let make_scene = |plan| Frame {
                extent,
                paint: vec![
                    solid(0., 0., 256., 256., [0.12, 0.18, 0.28, 1.]),
                    solid(0., 0., 128., 128., [0.92, 0.85, 0.78, 1.]),
                    solid(96., 40., 64., 64., [0.15, 0.75, 0.35, 1.]),
                    solid(160., 20., 70., 90., [0.85, 0.20, 0.30, 1.]),
                    Paint::Backdrop(plan),
                ],
            };
            let px_ref = vk.render(&painter_ref, &mut canvas0, &target0, &make_scene(plan_ref));
            let px_budget = vk.render(
                &painter_budget,
                &mut canvas1,
                &target1,
                &make_scene(plan_budget),
            );
            let diff = max_channel_diff(&px_ref, &px_budget);
            let mut diffs: Vec<u8> = px_ref
                .iter()
                .zip(px_budget.iter())
                .map(|(&a, &b)| a.abs_diff(b))
                .collect();
            let mean_abs: f64 =
                diffs.iter().map(|&d| f64::from(d)).sum::<f64>() / diffs.len() as f64;
            diffs.sort_unstable();
            let p99 = diffs[(diffs.len() * 99) / 100];
            eprintln!("sigma={sigma}: max_diff={diff}/255 p99={p99}/255 mean_abs={mean_abs:.4}/255");
            assert!(
                mean_abs <= 1.5,
                "sigma={sigma}: step=8 vs step=4 mean_abs={mean_abs:.4} exceeded 1.5/255"
            );
            assert!(
                p99 <= 4 && diff <= 8,
                "sigma={sigma}: step=8 vs step=4 p99={p99} max_diff={diff} exceeded bounds"
            );
        }
    }
}

#[test]
fn backdrop_new_with_cache_populates_and_reuses_cache() {
    let Some(vk) = VkTest::open() else {
        eprintln!("SKIP: no compatible Vulkan device available on host");
        return;
    };
    unsafe {
        let cache = vk
            .device
            .create_pipeline_cache(&vk::PipelineCacheCreateInfo::default(), None)
            .unwrap();
        let painter = Painter::new_with_cache(&vk.device, vk.memory, RGBA, cache).unwrap();
        let data = vk.device.get_pipeline_cache_data(cache).unwrap();
        assert!(
            !data.is_empty(),
            "Painter::new_with_cache must populate VkPipelineCache"
        );
        // Reusing the serialized cache in a second Painter must succeed cleanly.
        let cache2 = vk
            .device
            .create_pipeline_cache(
                &vk::PipelineCacheCreateInfo::default().initial_data(&data),
                None,
            )
            .unwrap();
        let painter2 = Painter::new_with_cache(&vk.device, vk.memory, RGBA, cache2).unwrap();
        drop(painter2);
        drop(painter);
        vk.device.destroy_pipeline_cache(cache2, None);
        vk.device.destroy_pipeline_cache(cache, None);
    }
}

#[test]
fn post_blur_material_animation_hits_cache_and_matches_fresh_vulkan() {
    let Some(vk) = VkTest::open() else {
        eprintln!("SKIP: no compatible Vulkan device available on host");
        return;
    };
    let extent = vk::Extent2D {
        width: 256,
        height: 256,
    };
    let full = vk::Rect2D::default().extent(extent);
    unsafe {
        let painter = Painter::new(&vk.device, vk.memory, RGBA).unwrap();
        let target = vk.create_target(extent);
        let mut canvas = Canvas::new_rgba_transfer(&painter, target.tex).unwrap();

        let ref_target = vk.create_target(extent);

        let steps = [
            (0.2f32, [0.1f32, 0.1, 0.2, 0.3], 0.0f32, 1.0f32),
            (0.6, [0.2, 0.3, 0.1, 0.4], 8.0, 1.3),
            (0.85, [0.4, 0.2, 0.3, 0.5], 12.0, 1.6),
            (1.0, [0.2, 0.2, 0.25, 0.25], 16.0, 1.8),
        ];
        for (idx, &(opacity, tint, corner_radius, sat)) in steps.iter().enumerate() {
            let plan = Plan::with_saturation(
                extent,
                Layer {
                    bounds: [16., 16., 224., 80.],
                    clip: full,
                    sigma: 8.0,
                    corner_radius,
                    tint,
                    opacity,
                },
                sat,
            )
            .unwrap()
            .unwrap();
            let frame = Frame {
                extent,
                paint: vec![
                    solid(0., 0., 256., 256., [0.15, 0.25, 0.45, 1.]),
                    solid(40., 20., 80., 80., [0.9, 0.4, 0.2, 1.]),
                    Paint::Backdrop(plan),
                ],
            };
            let px = vk.render(&painter, &mut canvas, &target, &frame);
            // Fresh uncached reference painter per step to ensure byte-exact output.
            let fresh_painter = Painter::new(&vk.device, vk.memory, RGBA).unwrap();
            let mut fresh_canvas = Canvas::new_rgba_transfer(&fresh_painter, ref_target.tex).unwrap();
            let px_ref = vk.render(&fresh_painter, &mut fresh_canvas, &ref_target, &frame);
            assert_eq!(
                max_channel_diff(&px, &px_ref),
                0,
                "post-blur animation frame {idx} must be byte-exact"
            );
            drop(fresh_canvas);
            drop(fresh_painter);
        }
        let stats = painter.backdrop_cache_stats();
        assert_eq!(stats.misses, 1, "only frame 0 should miss");
        assert_eq!(stats.hits, 3, "frames 1..3 must all hit cache");
    }
}

#[test]
fn nested_backdrop_invalidates_when_lower_tint_or_opacity_changes() {
    let Some(vk) = VkTest::open() else {
        eprintln!("SKIP: no compatible Vulkan device available on host");
        return;
    };
    let extent = vk::Extent2D {
        width: 256,
        height: 256,
    };
    let full = vk::Rect2D::default().extent(extent);
    unsafe {
        let painter = Painter::new(&vk.device, vk.memory, RGBA).unwrap();
        let target = vk.create_target(extent);
        let mut canvas = Canvas::new_rgba_transfer(&painter, target.tex).unwrap();

        let ref_target = vk.create_target(extent);

        let make_nested = |lower_tint: [f32; 4], lower_opacity: f32| {
            let plan_a = Plan::new(
                extent,
                Layer {
                    bounds: [0., 0., 256., 128.],
                    clip: full,
                    sigma: 6.0,
                    corner_radius: 0.,
                    tint: lower_tint,
                    opacity: lower_opacity,
                },
            )
            .unwrap()
            .unwrap();
            let plan_b = Plan::new(
                extent,
                Layer {
                    bounds: [32., 16., 192., 80.],
                    clip: full,
                    sigma: 6.0,
                    corner_radius: 8.,
                    tint: [0.1, 0.1, 0.1, 0.2],
                    opacity: 0.9,
                },
            )
            .unwrap()
            .unwrap();
            Frame {
                extent,
                paint: vec![
                    solid(0., 0., 256., 256., [0.2, 0.3, 0.5, 1.]),
                    solid(60., 20., 100., 90., [0.9, 0.8, 0.1, 1.]),
                    Paint::Backdrop(plan_a),
                    Paint::Backdrop(plan_b),
                ],
            }
        };

        let f1 = make_nested([0.4, 0.1, 0.1, 0.5], 0.8);
        let px1 = vk.render(&painter, &mut canvas, &target, &f1);
        let s1 = painter.backdrop_cache_stats();
        assert_eq!((s1.hits, s1.misses), (0, 2));

        // Change lower backdrop's tint & opacity: Backdrop A must HIT, Backdrop B must MISS!
        let f2 = make_nested([0.1, 0.6, 0.2, 0.7], 0.5);
        let px2 = vk.render(&painter, &mut canvas, &target, &f2);
        let s2 = painter.backdrop_cache_stats();
        assert_eq!(s2.hits, 1, "lower backdrop A must hit cache");
        assert_eq!(s2.misses, 3, "upper nested backdrop B must invalidate and miss");

        let fresh_painter = Painter::new(&vk.device, vk.memory, RGBA).unwrap();
        let mut fresh_canvas = Canvas::new_rgba_transfer(&fresh_painter, ref_target.tex).unwrap();
        let px2_ref = vk.render(&fresh_painter, &mut fresh_canvas, &ref_target, &f2);
        assert_eq!(
            max_channel_diff(&px2, &px2_ref),
            0,
            "nested backdrop after lower tint change must match fresh uncached render"
        );
        assert_ne!(px1, px2);
    }
}

#[test]
fn painter_descriptor_freelist_reuses_sets_without_pool_exhaustion() {
    let Some(vk) = VkTest::open() else {
        eprintln!("SKIP: no compatible Vulkan device available on host");
        return;
    };
    let extent = vk::Extent2D {
        width: 64,
        height: 64,
    };
    let full = vk::Rect2D::default().extent(extent);
    unsafe {
        let mut painter = Painter::new(&vk.device, vk.memory, RGBA).unwrap();
        let target = vk.create_target(extent);
        let mut canvas = Canvas::new_rgba_transfer(&painter, target.tex).unwrap();
        // Reuse one valid VkImageView across 2,000 sequential texture IDs (> pool max_sets=1024).
        let src = vk.create_target(extent);
        for id in 1..=2000u32 {
            let quad = Quad {
                dst: [0., 0., 64., 64.],
                mask: [0.; 4],
                uv: [0., 0., 1., 1.],
                rgba: [1.; 4],
                opacity: 1.,
                radius: 0.,
            };
            let frame = Frame {
                extent,
                paint: vec![Paint::Image(full, quad, id, src.tex.view)],
            };
            painter.prepare(&frame).expect("prepare must reuse descriptor freelist");
            if id == 2000 {
                let _ = vk.render(&painter, &mut canvas, &target, &frame);
            }
            painter.release(id).unwrap();
        }
    }
}
