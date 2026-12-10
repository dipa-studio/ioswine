// SPDX-License-Identifier: MIT
use super::*;
use ioswine_backdrop::{Binding, Layer, Plan, Renderer};
use std::time::{Duration, Instant};

const SLOTS: usize = 3;
const WARMUP: usize = 24;
struct Pending {
    frame: usize,
    start: Instant,
}
struct Slot {
    image: Texture,
    fb: vk::Framebuffer,
    backdrop: Binding,
    cmd: vk::CommandBuffer,
    fence: vk::Fence,
    used: bool,
    pending: Option<Pending>,
}

struct Timings {
    service: Vec<f64>,
    composition: Vec<f64>,
    interval: Vec<f64>,
    latency: Vec<f64>,
    last: Option<Instant>,
}
impl Timings {
    unsafe fn retire(
        &mut self,
        ctx: &Context,
        slot: &mut Slot,
        pool: Option<vk::QueryPool>,
        index: usize,
    ) -> Result<()> {
        let Some(p) = slot.pending.as_ref() else {
            return Ok(());
        };
        ctx.wait(slot.fence)?;
        let now = Instant::now();
        if p.frame >= WARMUP {
            self.latency.push((now - p.start).as_secs_f64() * 1000.);
            if let Some(last) = self.last {
                self.interval.push((now - last).as_secs_f64() * 1000.);
            }
            self.last = Some(now);
            if let Some(pool) = pool {
                let mut ticks = [0u64; 3];
                ctx.d.get_query_pool_results(
                    pool,
                    (index * 3) as u32,
                    &mut ticks,
                    vk::QueryResultFlags::TYPE_64,
                )?;
                let mask = u64::MAX >> (64 - ctx.timestamp_bits);
                let ms = |a: u64, b: u64| {
                    (b.wrapping_sub(a) & mask) as f64 * ctx.timestamp_period * 0.000001
                };
                self.service.push(ms(ticks[0], ticks[2]));
                self.composition.push(ms(ticks[1], ticks[2]));
            }
        }
        slot.pending.take();
        Ok(())
    }
}
fn summary(label: &str, data: &mut [f64]) {
    if data.is_empty() {
        println!("{label}=unavailable");
        return;
    }
    data.sort_by(f64::total_cmp);
    let q = |p: f64| data[((data.len() as f64 * p).ceil() as usize).saturating_sub(1)];
    let slow = data.iter().filter(|&&ms| ms > 1000. / 60.).count();
    println!(
        "{label} n={} p50_ms={:.3} p95_ms={:.3} p99_ms={:.3} max_ms={:.3} over_16.667ms={slow}",
        data.len(),
        q(0.5),
        q(0.95),
        q(0.99),
        q(1.)
    );
}

pub(super) unsafe fn run(
    ctx: &Context,
    extent: Size,
    frames: usize,
    material: Option<(f32, f32)>,
) -> Result<()> {
    if extent.width < 192
        || extent.height < 128
        || extent.width.max(extent.height) > 8192
        || !(4..=100000).contains(&frames)
    {
        return Err("invalid benchmark extent or frame count".into());
    }
    let w = extent.width as f32;
    let h = extent.height as f32;
    let scale = if material.is_some() {
        w / 360.
    } else {
        w / 390.
    };
    let (sigma, saturation) = material.unwrap_or((4. * scale, 1.));
    let bar = |bounds, tint| {
        Plan::with_saturation(
            extent,
            Layer {
                bounds,
                clip: rect(extent),
                sigma,
                corner_radius: 0.,
                tint,
                opacity: 1.,
            },
            saturation,
        )
        .map(|p| p.unwrap())
    };
    let plans = [
        bar([0., 0., w, (72. * scale).round()], [0.24; 4])?,
        bar(
            [0., h - (79. * scale).round(), w, h],
            [0.009, 0.012, 0.018, 0.30],
        )?,
    ];
    let cap = size(
        plans[0]
            .work_extent()
            .width
            .max(plans[1].work_extent().width),
        plans[0]
            .work_extent()
            .height
            .max(plans[1].work_extent().height),
    );
    let mut o = Objects::new(&ctx.d);
    let art = Art::new(&mut o, BGRA)?;
    let renderer = Renderer::new(&ctx.d, ctx.memory, BGRA)?;
    let mut slots = Vec::new();
    for _ in 0..SLOTS {
        let tex = ctx.texture(&mut o, rect(extent), BGRA)?;
        let fb = o.framebuffer(art.pass, tex.view, extent)?;
        let (cmd, fence) = ctx.commands(&mut o)?;
        slots.push(Slot {
            image: tex,
            fb,
            backdrop: Binding::new(&renderer, tex, tex, cap)?,
            cmd,
            fence,
            used: false,
            pending: None,
        });
    }
    let timestamps = if ctx.timestamp_bits == 0 {
        None
    } else {
        let p = ctx.d.create_query_pool(
            &vk::QueryPoolCreateInfo::default()
                .query_type(vk::QueryType::TIMESTAMP)
                .query_count((SLOTS * 3) as u32),
            None,
        )?;
        o.own(move |d| d.destroy_query_pool(p, None));
        Some(p)
    };
    let d = &ctx.d;
    let mut timing = Timings {
        service: vec![],
        composition: vec![],
        interval: vec![],
        latency: vec![],
        last: None,
    };
    let record = |s: &Slot, i: usize, frame: usize| -> Result<()> {
        let cmd = s.cmd;
        ctx.begin(cmd)?;
        let tick = |n| {
            if let Some(pool) = timestamps {
                d.cmd_write_timestamp(
                    cmd,
                    if n == 0 {
                        vk::PipelineStageFlags::TOP_OF_PIPE
                    } else {
                        vk::PipelineStageFlags::BOTTOM_OF_PIPE
                    },
                    pool,
                    (i * 3) as u32 + n,
                );
            }
        };
        if let Some(pool) = timestamps {
            d.cmd_reset_query_pool(cmd, pool, (i * 3) as u32, 3);
        }
        tick(0);
        transition(
            d,
            cmd,
            s.image.image,
            if s.used { State::color() } else { undefined() },
            State::color(),
        );
        art.draw(d, cmd, s.fb, extent, rect(extent), frame as i32, false);
        tick(1);
        for p in &plans {
            s.backdrop.record(cmd, p, State::color(), State::color())?;
            transition(d, cmd, s.image.image, State::color(), State::color());
            art.draw(d, cmd, s.fb, extent, p.draw_rect(), frame as i32, true);
        }
        tick(2);
        ctx.submit(cmd, s.fence)
    };
    let total = WARMUP + frames;
    let mut start = Instant::now();
    let mut wall = Duration::ZERO;
    // Preserve valid resource lifetimes even on a record/submit failure with other slots in flight.
    let result = (|| -> Result<()> {
        for frame in 0..total {
            if frame == WARMUP {
                for i in 0..SLOTS {
                    timing.retire(ctx, &mut slots[i], timestamps, i)?;
                }
                start = Instant::now();
            }
            let i = frame % SLOTS;
            let s = &mut slots[i];
            timing.retire(ctx, s, timestamps, i)?;
            let begin = Instant::now();
            record(s, i, frame)?;
            s.used = true;
            s.pending = Some(Pending {
                frame,
                start: begin,
            });
        }
        for i in (total - SLOTS..total).map(|frame| frame % SLOTS) {
            timing.retire(ctx, &mut slots[i], timestamps, i)?;
        }
        wall = start.elapsed();
        Ok(())
    })();
    if result.is_err() {
        for s in &slots {
            if s.pending.is_some() {
                let _ = ctx.wait(s.fence);
            }
        }
    }
    result?;
    println!("headless={}x{} frames={} warmup={} slots={} changing_scene=GPU classic_bars=2 sigma_px={sigma:.2} saturation={saturation:.3} bounded_scratch={}x{} wall_s={:.3} completed_fps={:.2} pixel_readbacks=0 display=unmeasured",extent.width,extent.height,frames,WARMUP,SLOTS,cap.width,cap.height,wall.as_secs_f64(),frames as f64/wall.as_secs_f64());
    summary("queue_gpu_frame", &mut timing.service);
    summary("queue_gpu_bars_and_foreground", &mut timing.composition);
    summary("retired_fence_interval", &mut timing.interval);
    summary("cpu_record_to_observed_fence_3slots", &mut timing.latency);
    Ok(())
}
