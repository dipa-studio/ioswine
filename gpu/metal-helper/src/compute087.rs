use super::*;
use std::collections::BTreeMap;

pub(crate) struct Dispatch<'a> {
    pub mode: u32,
    pub extent: [u32; 3],
    pub local: [u32; 3],
    pub data: BTreeMap<u32, &'a [u8]>,
    pub buffers: HashMap<u32, (u32, u32)>,
    pub textures: HashMap<u32, u32>,
    pub samplers: HashMap<u32, u32>,
    pub shared: HashMap<u32, u32>,
}
impl<'a> Dispatch<'a> {
    fn parse(mut c: Cursor<'a>) -> Result<Self> {
        let mut d = Self {
            mode: c.u()?,
            extent: c.words()?,
            local: c.words()?,
            data: Default::default(),
            buffers: Default::default(),
            textures: Default::default(),
            samplers: Default::default(),
            shared: Default::default(),
        };
        let n = c.u()?;
        if d.mode > 2 || d.local.contains(&0) || n > 206 {
            return Err("invalid dispatch header".into());
        }
        for _ in 0..n {
            let [kind, slot, value] = c.words()?;
            let ok = match kind {
                0 | 4 if slot < 31 => {
                    let offset = c.u()?;
                    let root = if kind == 0 {
                        if value == 0 || d.data.insert(slot, c.take(value as usize)?).is_some() {
                            return Err("invalid buffer payload".into());
                        }
                        slot
                    } else {
                        value
                    };
                    d.data
                        .get(&root)
                        .is_some_and(|v| (offset as usize) < v.len())
                        && d.buffers.insert(slot, (root, offset)).is_none()
                }
                1 if slot < 128 && value != 0 => d.textures.insert(slot, value).is_none(),
                2 if slot < 16 && value != 0 => d.samplers.insert(slot, value).is_none(),
                3 if slot < 31 && value != 0 => d.shared.insert(slot, value).is_none(),
                _ => false,
            };
            if !ok {
                return Err("invalid or duplicate compute binding".into());
            }
        }
        c.done()?;
        Ok(d)
    }
    pub fn groups(&self) -> [u32; 3] {
        std::array::from_fn(|i| {
            if self.mode == 1 {
                self.extent[i].div_ceil(self.local[i])
            } else {
                self.extent[i]
            }
        })
    }
}
impl Session {
    pub(super) fn compute087(&mut self, op: u32, mut c: Cursor) -> Result<Reply> {
        if op == 0x870b {
            let lib = c.u()?;
            let n = c.u()? as usize;
            if n == 0 || n > 4096 {
                return Err("invalid kernel name length".into());
            }
            let name = std::str::from_utf8(c.take(n)?)?;
            c.done()?;
            let id = self.id()?;
            let lib = &self.libs.get(&lib).ok_or("unknown compute library")?.1;
            let kernel = self.gpu.kernel(lib, name)?;
            let [limit, width, shared] = kernel.info;
            let writes = kernel.writable_textures();
            self.kernels.insert(id, kernel);
            Ok(Reply::Bytes(
                [id, limit, width, shared]
                    .into_iter()
                    .chain(writes)
                    .flat_map(u32::to_le_bytes)
                    .collect(),
            ))
        } else {
            let kernel = self
                .kernels
                .get(&c.u()?)
                .ok_or("unknown compute pipeline")?;
            self.gpu
                .dispatch_compute(kernel, &Dispatch::parse(c)?, &self.resources)
                .map(Reply::Bytes)
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    fn words(v: &[u32]) -> Vec<u8> {
        v.iter().flat_map(|w| w.to_le_bytes()).collect()
    }
    fn kernel(s: &mut Session, lib: u32, name: &str) -> Result<u32> {
        let mut req = words(&[lib, name.len() as u32]);
        req.extend(name.as_bytes());
        let r = s.dispatch(0x870b, &req)?;
        assert_eq!(r.len(), 32);
        Ok(Cursor(&r).u()?)
    }
    #[test]
    fn dispatch_writes_exact_grid_and_indirect_groups() -> Result<()> {
        let mut s = crate::tests::test_session()?;
        let src=b"kernel void add(device uint *out [[buffer(0)]], uint id [[thread_position_in_grid]]) {out[id] += 3u;}";
        let lib = Cursor(&s.dispatch(2, src)?).u()?;
        assert!(kernel(&mut s, lib, "missing").is_err());
        let p = kernel(&mut s, lib, "add")?;
        for (mode, extent, count) in [(0, 2, 8), (1, 5, 5), (2, 2, 8)] {
            let mut req = words(&[p, mode, extent, 1, 1, 4, 1, 1, 1, 0, 0, 36, 4]);
            req.extend(words(&[7; 9]));
            let result = s.dispatch(0x870c, &req)?;
            let mut expected = [7; 9];
            expected[1..=count].fill(10);
            assert_eq!(result, words(&expected));
            req.push(0);
            assert!(s.dispatch(0x870c, &req).is_err());
        }
        assert!(s
            .dispatch(0x870c, &words(&[p, 0, 1, 1, 1, 0, 1, 1, 0]))
            .is_err());
        s.dispatch(7, &words(&[p]))?;
        assert!(s
            .dispatch(0x870c, &words(&[p, 0, 1, 1, 1, 1, 1, 1, 0]))
            .is_err());
        Ok(())
    }
    #[test]
    fn storage_image_to_transfer_after_threadgroup_barrier() -> Result<()> {
        let mut s = crate::tests::test_session()?;
        if !s.gpu.scalar.storage_write {
            return Ok(());
        }
        let src=br#"kernel void paint(texture2d<float, access::write> dst [[texture(0)]], threadgroup uint *tile [[threadgroup(0)]], uint x [[thread_position_in_threadgroup]], uint g [[threadgroup_position_in_grid]], uint n [[threads_per_threadgroup]]) {
            tile[x]=x;threadgroup_barrier(mem_flags::mem_threadgroup);
            dst.write(float4(float(tile[n-x-1])/3.0,0.0,0.0,1.0),uint2(g*n+x,0));
        }"#;
        let lib = Cursor(&s.dispatch(2, src)?).u()?;
        let p = kernel(&mut s, lib, "paint")?;
        let im = Cursor(&s.dispatch(0x8701, &words(&[70, 8, 1, 1, 1, 1, 512 | 8, 2]))?).u()?;
        s.dispatch(
            0x870c,
            &words(&[p, 0, 2, 1, 1, 4, 1, 1, 2, 1, 0, im, 3, 0, 16]),
        )?;
        let bytes = s.dispatch(0x8707, &words(&[im, 0, 0, 0, 0, 8, 1]))?;
        for (i, pixel) in bytes.chunks_exact(4).enumerate() {
            assert_eq!(pixel, [255 - 85 * (i % 4) as u8, 0, 0, 255]);
        }
        Ok(())
    }
    #[test]
    fn transfer_to_compute_sampler_and_aliased_buffers() -> Result<()> {
        let mut s = crate::tests::test_session()?;
        let src=br#"kernel void sampleTex(texture2d<float> tex [[texture(2)]], sampler smp [[sampler(1)]], device float *out [[buffer(0)]], constant float *add [[buffer(1)]]) {
            out[0] = tex.sample(smp,float2(0.5,0.5),level(0.0)).r + add[0];
        }"#;
        let lib = Cursor(&s.dispatch(2, src)?).u()?;
        let p = kernel(&mut s, lib, "sampleTex")?;
        let image = Cursor(&s.dispatch(0x8701, &words(&[70, 1, 1, 1, 1, 1, 17, 2]))?).u()?;
        s.dispatch(0x8704, &words(&[image, 0, 0, 0, 0, 1, 1, 4, 0xff0000ff]))?;
        let sampler = Cursor(&s.dispatch(11, &words(&[0, 0, 0, 0]))?).u()?;
        let mut req = words(&[p, 0, 1, 1, 1, 1, 1, 1, 4]);
        req.extend(words(&[0, 0, 8, 0, 0, 2f32.to_bits()]));
        req.extend(words(&[4, 1, 0, 4, 1, 2, image, 2, 1, sampler]));
        assert_eq!(
            s.dispatch(0x870c, &req)?,
            words(&[3f32.to_bits(), 2f32.to_bits()])
        );
        req.extend(words(&[1, 2, image]));
        req[32..36].copy_from_slice(&5u32.to_le_bytes());
        assert!(s.dispatch(0x870c, &req).is_err());
        Ok(())
    }
    #[test]
    fn air_compute_buffer() -> Result<()> {
        let mut s = crate::tests::test_session()?;
        let lib = Cursor(&s.dispatch(
            3,
            include_bytes!(concat!(env!("OUT_DIR"), "/colored.metallib")),
        )?)
        .u()?;
        let p = kernel(&mut s, lib, "scale_and_offset")?;
        let mut req = words(&[p, 0, 1, 1, 1, 4, 1, 1, 3]);
        for (slot, values) in [
            (0, &[1., 2., 3., 4.][..]),
            (1, &[0.; 4][..]),
            (2, &[2.][..]),
        ] {
            req.extend(words(&[0, slot, values.len() as u32 * 4, 0]));
            req.extend(values.iter().copied().flat_map(f32::to_le_bytes));
        }
        let r = s.dispatch(0x870c, &req)?;
        assert_eq!(
            &r[16..32],
            words(&[
                2f32.to_bits(),
                5f32.to_bits(),
                8f32.to_bits(),
                11f32.to_bits()
            ])
        );
        let mut tail = req;
        tail[4..8].copy_from_slice(&1u32.to_le_bytes());
        tail[8..12].copy_from_slice(&3u32.to_le_bytes());
        tail[20..24].copy_from_slice(&2u32.to_le_bytes());
        let r = s.dispatch(0x870c, &tail)?;
        assert_eq!(
            &r[16..32],
            words(&[2f32.to_bits(), 5f32.to_bits(), 8f32.to_bits(), 0])
        );
        Ok(())
    }
    #[test]
    #[ignore = "operator-provided app metallibs; set IOSWINE_METALLIB_ROOT"]
    fn app_compute_pipelines() -> Result<()> {
        let mut s = crate::tests::test_session()?;
        let root = PathBuf::from(std::env::var("IOSWINE_METALLIB_ROOT")?);
        // When the pinned packages are present, an unreadable library or a
        // newly rejected kernel must fail the regression test for that app.
        let mut baselines = [
            ("ph.telegra.Telegraph-13.5", 31, 0),
            ("com.google.ios.youtube-21.49.5", 18, 0),
            ("opencode-mobile-1.0.2", 2, 0),
        ];
        let mut dirs = vec![root.clone()];
        let (mut seen, mut passed) = (0, 0);
        while let Some(dir) = dirs.pop() {
            for entry in std::fs::read_dir(dir)? {
                let entry = entry?;
                let p = entry.path();
                if entry.file_type()?.is_dir() {
                    dirs.push(p);
                    continue;
                }
                if p.extension().and_then(|v| v.to_str()) != Some("metallib") {
                    continue;
                }
                let bytes = std::fs::read(&p)?;
                let lib = match metal2vulkan::library::Library::from_metallib(&bytes) {
                    Ok(lib) => lib,
                    Err(e) => {
                        eprintln!("{p:?}: {e}");
                        continue;
                    }
                };
                let names: Vec<_> = lib
                    .functions()
                    .filter(|f| f.stage == metal2vulkan::library::FunctionStage::Kernel)
                    .map(|f| f.name)
                    .collect();
                if names.is_empty() {
                    continue;
                }
                let handle = Cursor(&s.dispatch(3, &bytes)?).u()?;
                for name in names {
                    seen += 1;
                    match kernel(&mut s, handle, name) {
                        Ok(h) => {
                            passed += 1;
                            for (package, _, successes) in &mut baselines {
                                if p.starts_with(root.join(*package)) {
                                    *successes += 1;
                                }
                            }
                            s.dispatch(7, &words(&[h]))?;
                            eprintln!("OK {p:?} {name}")
                        }
                        Err(e) => {
                            let name_str: &str = &name;
                            let known_texture_gap = matches!(name_str,
                                "GenerateLinearInputs" | "GenerateNonlinearOutputs" |
                                "GenerateLUT" | "youtube::mediaengine::tonemap_3d_lut")
                                && p.components().any(|c| c.as_os_str() == "YouTube.app")
                                && e.to_string() == "unsupported AIR kernel texture type";
                            if !known_texture_gap {
                                return Err(format!("unexpected pipeline rejection {p:?} {name}: {e}").into());
                            }
                            eprintln!("REJECT {p:?} {name}: {e}");
                        }
                    }
                }
                s.dispatch(7, &words(&[handle]))?;
            }
        }
        eprintln!("kernel pipelines: {passed}/{seen}");
        assert!(passed > 0, "no compute pipeline was created");
        for (package, minimum, successes) in baselines {
            if root.join(package).is_dir() {
                assert!(successes >= minimum, "{package}: only {successes}/{minimum} pipelines created");
            }
        }
        Ok(())
    }
}
