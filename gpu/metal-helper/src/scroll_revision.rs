//! Feature-gated, one private ClassicScroll session. A content key never
//! travels from guest to helper; IW_SCROLL_TAGGED_SCENE only binds the run to
//! the original op20.
use crate::scene_identity::CompletedFrame;
use sha2::{Digest, Sha256};
use std::{
    env, fs,
    os::unix::fs::MetadataExt,
    path::{Path, PathBuf},
};

/// Reserved test-only diagnostic IWM2 opcodes (kept off production opcodes
/// such as 20 = IW_LAYER_SCENE and 21 = IW_VIBRANT_MATRIX).
pub(crate) const IW_SCROLL_TAGGED_SCENE: u32 = 0x7f00_0001;
pub(crate) const IW_SCROLL_SESSION: u32 = 0x7f00_0002;

/// Unwrap a test-only tagged scene submission (`IW_SCROLL_TAGGED_SCENE`) into
/// its 16-byte run tag and inner op20 scene payload. Non-matching opcodes
/// (including production op 21 `IW_VIBRANT_MATRIX` and op 22) pass through.
pub(crate) fn unwrap_tagged_scene<'a>(
    op: u32,
    body: &'a [u8],
    authorized: impl FnOnce(&[u8; 16]) -> bool,
) -> Result<Option<(&'a [u8; 16], &'a [u8])>, &'static str> {
    if op != IW_SCROLL_TAGGED_SCENE {
        return Ok(None);
    }
    let (tag, scene) = body
        .split_first_chunk::<16>()
        .ok_or("invalid scroll capture")?;
    if !authorized(tag) || scene.get(12..16) != Some(&1u32.to_le_bytes()) {
        return Err("inactive scroll capture");
    }
    Ok(Some((tag, scene)))
}

pub(crate) fn parse_session_tag(
    body: &[u8],
    already_bound: bool,
    has_scanout: bool,
    next_handle: u32,
) -> Result<[u8; 16], &'static str> {
    let tag: [u8; 16] = body.try_into().map_err(|_| "invalid scroll session")?;
    if already_bound
        || has_scanout
        || next_handle != 0
        || !tag
            .iter()
            .all(|b| b.is_ascii_digit() || (b'a'..=b'f').contains(b))
        || env::var("IOSWINE_YATTEE_REVISIONS").as_deref() != Ok("1")
        || !env::var("IOSWINE_SCROLL_RUN").is_ok_and(|v| v.as_bytes() == tag)
    {
        return Err("invalid scroll session");
    }
    Ok(tag)
}

#[repr(C)]
#[derive(Default)]
struct Image {
    sha: [u8; 32],
    width: u32,
    height: u32,
    flags: u32,
}
#[repr(C)]
struct Binding {
    id: u32,
    image: Image,
}
type Hash = unsafe extern "C" fn(*const u8, u32, *mut u8);
#[link(name = "scroll_revision", kind = "static")]
extern "C" {
    fn scroll_image_id(data: *const u8, bytes: usize, w: u32, h: u32, sha: Hash, out: *mut Image);
    fn scroll_rows_id(
        body: *const u8,
        bytes: usize,
        images: *const Binding,
        n: usize,
        run: *const u8,
        sha: Hash,
    ) -> u64;
}
unsafe extern "C" fn sha(data: *const u8, bytes: u32, out: *mut u8) {
    let digest = Sha256::digest(std::slice::from_raw_parts(data, bytes as usize));
    std::ptr::copy_nonoverlapping(digest.as_ptr(), out, 32);
}

fn private_dir(path: &Path, owner: u32) -> bool {
    fs::symlink_metadata(path)
        .is_ok_and(|m| m.is_dir() && m.uid() == owner && m.mode() & 0o7777 == 0o700)
}
fn stage_owner(stage: &Path, uid: u32, expected: &str) -> bool {
    let path = stage.join("owner");
    fs::symlink_metadata(&path).is_ok_and(|m| {
        m.is_file() && m.uid() == uid && m.mode() & 0o077 == 0 && m.len() == expected.len() as u64
    }) && fs::read(path).is_ok_and(|v| v == expected.as_bytes())
}
pub(crate) struct ScrollRun {
    run: String,
    stage: PathBuf,
    permit: PathBuf,
    owner: u32,
    images: Vec<Binding>,
    generation: Option<u64>,
    last_frame: u64,
    last_seq: u32,
}
impl ScrollRun {
    /// Called for a dedicated helper connection after SO_PEERCRED and successful
    /// IWC1 negotiation. Check the *actual bound socket path*, not a name claimed by the guest.
    pub(crate) fn from_env(
        device: &str,
        pid: u32,
        generation: u64,
        socket: &Path,
        tag: &[u8; 16],
    ) -> Option<Self> {
        let run = env::var("IOSWINE_SCROLL_RUN").ok()?;
        let scope = env::var("IOSWINE_SCROLL_SCOPE").ok()?;
        let seconds = env::var("IOSWINE_SCROLL_SECONDS").ok()?;
        let stage = PathBuf::from(format!("/data/local/tmp/ioswine/scroll-{run}"));
        let owner = unsafe { libc::geteuid() };
        if pid < 2
            || run.as_bytes() != tag
            || generation == 0
            || run.len() != 16
            || !run
                .bytes()
                .all(|b| b.is_ascii_digit() || (b'a'..=b'f').contains(&b))
            || env::var("IOSWINE_YATTEE_REVISIONS").as_deref() != Ok("1")
            || env::var("IOSWINE_TIMING_RUN").as_deref() != Ok(run.as_str())
            || !matches!(scope.as_str(), "private" | "physical")
            || !matches!(seconds.as_str(), "60" | "600")
            || socket != stage.join("iwm.sock")
            || !private_dir(&stage, owner)
            || !stage_owner(&stage, owner, &format!("{run} {scope} {seconds}\n"))
            || crate::scene_identity::ClassicRun::from_env(device, generation).is_none()
        {
            return None;
        }
        let permit = stage.join(format!("allow-{scope}-{pid}-{seconds}"));
        Some(Self {
            run,
            stage,
            permit,
            owner,
            images: Vec::new(),
            generation: Some(generation),
            last_frame: 0,
            last_seq: 0,
        })
    }
    fn granted(&self) -> bool {
        private_dir(&self.stage, self.owner)
            && private_dir(&self.stage.join("consumed"), self.owner)
            && private_dir(&self.permit, self.owner)
    }
    pub(crate) fn upload(&mut self, id: u32, w: u32, h: u32, bgra: &[u8]) {
        if self.images.len() >= 512 || self.images.iter().any(|b| b.id == id) {
            self.generation = None;
            return;
        }
        let mut image = Image::default();
        unsafe { scroll_image_id(bgra.as_ptr(), bgra.len(), w, h, sha, &mut image) };
        self.images.push(Binding { id, image });
    }
    pub(crate) fn release(&mut self, id: u32) {
        self.images.retain(|b| b.id != id);
    }
    pub(crate) fn authorizes(&self, tag: &[u8]) -> bool {
        self.generation.is_some() && self.run.as_bytes() == tag && self.granted()
    }
    pub(crate) fn completed(
        &mut self,
        tag: &[u8],
        body: &[u8],
        target: CompletedFrame,
    ) -> Option<String> {
        if self.generation != Some(target.generation) {
            self.generation = None;
            return None;
        }
        if !self.authorizes(tag) || !target.full_viewport() || target.frame <= self.last_frame {
            return None;
        }
        self.last_frame = target.frame;
        let word = |i: usize| Some(u32::from_le_bytes(body.get(i..i + 4)?.try_into().ok()?));
        let seq = word(16)?;
        if target.buffer != [word(0)?, word(4)?] || seq <= self.last_seq {
            return None;
        }
        self.last_seq = seq;
        let key = unsafe {
            scroll_rows_id(
                body.as_ptr(),
                body.len(),
                self.images.as_ptr(),
                self.images.len(),
                tag.as_ptr(),
                sha,
            )
        };
        (key != 0).then(|| {
            format!(
                "IWGPU/{}/{:016x}/{}/{seq}/{key}",
                self.run, target.generation, target.frame
            )
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::os::unix::fs::{DirBuilderExt, PermissionsExt};

    fn draw_record(
        kind: u32,
        texture: u32,
        dst: [f32; 4],
        clip: [f32; 4],
        uv: [f32; 4],
        rgba: [f32; 4],
        opacity: f32,
        sigma: f32,
    ) -> Vec<u8> {
        let mut out = Vec::with_capacity(100);
        out.extend(kind.to_le_bytes());
        out.extend(texture.to_le_bytes());
        for v in [
            dst[0], dst[1], dst[2], dst[3], clip[0], clip[1], clip[2], clip[3], 0., 0., 0., 0.,
            uv[0], uv[1], uv[2], uv[3], rgba[0], rgba[1], rgba[2], rgba[3], opacity, 0., sigma,
        ] {
            out.extend(v.to_le_bytes());
        }
        out
    }

    #[test]
    fn only_the_granted_completed_sequence_can_emit() {
        let tag = b"12345678abcdef01";
        let dir = std::env::temp_dir().join(format!(
            "ioswine-scroll-revision-test-emit-{}",
            std::process::id()
        ));
        let _ = fs::remove_dir_all(&dir);
        let permit = dir.join("allow-private-1234-60");
        let consumed = dir.join("consumed");
        let mk = |p: &Path| fs::DirBuilder::new().mode(0o700).create(p).unwrap();
        mk(&dir);
        mk(&consumed);
        let mut gate = ScrollRun {
            run: std::str::from_utf8(tag).unwrap().to_string(),
            stage: dir.clone(),
            permit: permit.clone(),
            owner: unsafe { libc::geteuid() },
            images: vec![],
            generation: Some(0x710),
            last_frame: 0,
            last_seq: 0,
        };
        assert!(!gate.authorizes(tag));
        mk(&permit);
        assert!(!gate.authorizes(b"12345678abcdef00"));
        let mut pixels = vec![255; 64 * 16 * 4];
        pixels[..64 * 4]
            .chunks_exact_mut(4)
            .for_each(|p| p[..3].fill(0));
        gate.upload(5, 64, 16, &pixels);
        gate.upload(7, 64, 16, &pixels);
        let mut b: Vec<u8> = [1080u32, 2400, 2, 1, 22]
            .into_iter()
            .flat_map(u32::to_le_bytes)
            .collect();
        for (id, y) in [(5u32, 600.), (7u32, 900.)] {
            b.extend(draw_record(
                2,
                id,
                [96., y, 192., 48.],
                [0., 0., 1080., 2400.],
                [0., 0., 1., 1.],
                [0.; 4],
                1.,
                0.,
            ));
        }
        let f = CompletedFrame {
            generation: 0x710,
            frame: 9,
            buffer: [1080, 2400],
            canvas: [360, 800],
            crop: [0, 0, 1080, 2400],
            destination: [0, 0, 360, 800],
        };
        let a = gate.completed(tag, &b, f).unwrap();
        // Independently encoded LE geometry and Python hashlib SHA-256.
        assert_eq!(
            a,
            "IWGPU/12345678abcdef01/0000000000000710/9/22/4266459288959354008"
        );
        assert!(gate.completed(tag, &b, f).is_none());
        assert!(gate
            .completed(tag, &b, CompletedFrame { frame: 10, ..f })
            .is_none());
        b[16..20].copy_from_slice(&24u32.to_le_bytes()); // no completion for sequence 23
        let c = gate
            .completed(tag, &b, CompletedFrame { frame: 12, ..f })
            .unwrap();
        assert_eq!(a.rsplit('/').next(), c.rsplit('/').next());
        gate.release(5);
        b[16..20].copy_from_slice(&25u32.to_le_bytes());
        assert!(gate
            .completed(tag, &b, CompletedFrame { frame: 13, ..f })
            .is_none());
        gate.upload(5, 64, 16, &pixels);
        fs::remove_dir(&permit).unwrap();
        assert!(gate
            .completed(tag, &b, CompletedFrame { frame: 14, ..f })
            .is_none());
        assert!(gate
            .completed(
                tag,
                &b,
                CompletedFrame {
                    generation: 0x711,
                    frame: 15,
                    ..f
                }
            )
            .is_none());
        assert!(gate.generation.is_none());
        fs::remove_dir(consumed).unwrap();
        fs::remove_dir(dir).unwrap();
    }

    #[test]
    fn high_diagnostic_opcodes_never_intercept_production_op21_or_op22() {
        assert_eq!(IW_SCROLL_TAGGED_SCENE, 0x7f00_0001);
        assert_eq!(IW_SCROLL_SESSION, 0x7f00_0002);
        let tag = b"12345678abcdef01";
        let op20_scanout: Vec<u8> = [1080u32, 2400, 0, 1, 1]
            .into_iter()
            .flat_map(u32::to_le_bytes)
            .collect();
        let mut tagged = tag.to_vec();
        tagged.extend(&op20_scanout);
        // Production op 21 (IW_VIBRANT_MATRIX, 80-byte matrix or tagged-looking body)
        // and op 22 are never intercepted by scroll revision handling.
        assert_eq!(unwrap_tagged_scene(21, &[0u8; 80], |_| true), Ok(None));
        assert_eq!(unwrap_tagged_scene(21, &tagged, |_| true), Ok(None));
        assert_eq!(unwrap_tagged_scene(22, tag, |_| true), Ok(None));
        assert_eq!(unwrap_tagged_scene(20, &op20_scanout, |_| true), Ok(None));
        assert_eq!(
            unwrap_tagged_scene(IW_SCROLL_TAGGED_SCENE, &tagged, |t| t == tag),
            Ok(Some((tag, op20_scanout.as_slice())))
        );
        assert_eq!(
            unwrap_tagged_scene(IW_SCROLL_TAGGED_SCENE, &tagged, |_| false),
            Err("inactive scroll capture")
        );
        let mut tagged_readback = tagged.clone();
        tagged_readback[16 + 12..16 + 16].copy_from_slice(&0u32.to_le_bytes());
        assert_eq!(
            unwrap_tagged_scene(IW_SCROLL_TAGGED_SCENE, &tagged_readback, |_| true),
            Err("inactive scroll capture")
        );
        assert_eq!(
            unwrap_tagged_scene(IW_SCROLL_TAGGED_SCENE, &[0u8; 15], |_| true),
            Err("invalid scroll capture")
        );
        assert_eq!(
            parse_session_tag(&[0u8; 15], false, false, 0),
            Err("invalid scroll session")
        );
        assert_eq!(
            parse_session_tag(tag, true, false, 0),
            Err("invalid scroll session")
        );
        assert_eq!(
            parse_session_tag(tag, false, true, 0),
            Err("invalid scroll session")
        );
        assert_eq!(
            parse_session_tag(tag, false, false, 1),
            Err("invalid scroll session")
        );
    }

    #[test]
    fn kind5_vibrant_mask_occludes_body_without_becoming_row_or_hashing_handles() {
        let tag = b"12345678abcdef01";
        let mut pixels = vec![255; 64 * 16 * 4];
        pixels[..64 * 4]
            .chunks_exact_mut(4)
            .for_each(|p| p[..3].fill(0));
        let mut image = Image::default();
        unsafe { scroll_image_id(pixels.as_ptr(), pixels.len(), 64, 16, sha, &mut image) };
        let bindings = [
            Binding {
                id: 5,
                image: Image {
                    sha: image.sha,
                    width: image.width,
                    height: image.height,
                    flags: image.flags,
                },
            },
            Binding { id: 7, image },
        ];
        let row0 = draw_record(
            2,
            5,
            [96., 600., 192., 48.],
            [0., 0., 1080., 2400.],
            [0., 0., 1., 1.],
            [0.; 4],
            1.,
            0.,
        );
        let row1 = draw_record(
            2,
            7,
            [96., 900., 192., 48.],
            [0., 0., 1080., 2400.],
            [0., 0., 1., 1.],
            [0.; 4],
            1.,
            0.,
        );
        let eval = |draws: &[&[u8]]| -> u64 {
            let mut packet: Vec<u8> = [1080u32, 2400, draws.len() as u32, 1, 22]
                .into_iter()
                .flat_map(u32::to_le_bytes)
                .collect();
            for d in draws {
                packet.extend_from_slice(d);
            }
            unsafe {
                scroll_rows_id(
                    packet.as_ptr(),
                    packet.len(),
                    bindings.as_ptr(),
                    bindings.len(),
                    tag.as_ptr(),
                    sha,
                )
            }
        };
        let baseline = eval(&[&row0, &row1]);
        assert_eq!(baseline, 4266459288959354008);
        // Valid kind5 outside body (tab bar / nav bar) with different handles leaves key unchanged.
        let tab_a = draw_record(
            5,
            88,
            [120., 2200., 60., 60.],
            [0., 0., 1080., 2400.],
            [0., 0., 1., 1.],
            [3., 1., 0., 0.],
            1.,
            0.,
        );
        let tab_b = draw_record(
            5,
            999,
            [120., 2200., 60., 60.],
            [0., 0., 1080., 2400.],
            [0., 0., 1., 1.],
            [16_777_216., 1., 0., 0.],
            1.,
            0.,
        );
        assert_eq!(eval(&[&row0, &row1, &tab_a]), baseline);
        assert_eq!(eval(&[&row0, &row1, &tab_b]), baseline);
        // Valid kind5 overlapping a body row acts as a conservative occluder.
        let occluder = draw_record(
            5,
            88,
            [100., 610., 40., 20.],
            [0., 0., 1080., 2400.],
            [0., 0., 1., 1.],
            [3., 1., 0., 0.],
            0.5,
            0.,
        );
        assert_eq!(eval(&[&row0, &row1, &occluder]), 0);
        // Kind5 can never be treated as an eligible text row.
        let kind5_row = draw_record(
            5,
            5,
            [96., 600., 192., 48.],
            [0., 0., 1080., 2400.],
            [0., 0., 1., 1.],
            [3., 1., 0., 0.],
            1.,
            0.,
        );
        assert_eq!(eval(&[&kind5_row, &row1]), 0);
        // Malformed kind5 records are rejected.
        for bad in [
            draw_record(5, 0, [120., 2200., 60., 60.], [0., 0., 1080., 2400.], [0., 0., 1., 1.], [3., 1., 0., 0.], 1., 0.),
            draw_record(5, 88, [120., 2200., 60., 60.], [0., 0., 1080., 2400.], [0., 0., 1., 1.], [0., 1., 0., 0.], 1., 0.),
            draw_record(5, 88, [120., 2200., 60., 60.], [0., 0., 1080., 2400.], [0., 0., 1., 1.], [1.5, 1., 0., 0.], 1., 0.),
            draw_record(5, 88, [120., 2200., 60., 60.], [0., 0., 1080., 2400.], [0., 0., 1., 1.], [16_777_218., 1., 0., 0.], 1., 0.),
            draw_record(5, 88, [120., 2200., 60., 60.], [0., 0., 1080., 2400.], [0., 0., 1., 1.], [3., 0., 0., 0.], 1., 0.),
            draw_record(5, 88, [120., 2200., 60., 60.], [0., 0., 1080., 2400.], [0., 0., 1., 1.], [3., 1., 0., 0.], 1., 1.),
        ] {
            assert_eq!(eval(&[&row0, &row1, &bad]), 0);
        }
    }

    #[test]
    fn stage_owner_and_from_env_reject_unqualified_sessions() {
        let dir = std::env::temp_dir().join(format!(
            "ioswine-scroll-revision-test-owner-{}",
            std::process::id()
        ));
        let _ = fs::remove_dir_all(&dir);
        fs::DirBuilder::new().mode(0o700).create(&dir).unwrap();
        let uid = unsafe { libc::geteuid() };
        let expected = "12345678abcdef01 private 60\n";
        let owner_file = dir.join("owner");
        assert!(!stage_owner(&dir, uid, expected));
        fs::write(&owner_file, expected).unwrap();
        fs::set_permissions(&owner_file, fs::Permissions::from_mode(0o600)).unwrap();
        assert!(stage_owner(&dir, uid, expected));
        assert!(!stage_owner(&dir, uid, "12345678abcdef01 physical 60\n"));
        fs::set_permissions(&owner_file, fs::Permissions::from_mode(0o644)).unwrap();
        assert!(!stage_owner(&dir, uid, expected));
        assert!(ScrollRun::from_env(
            "Adreno (TM) 730 | 5143:07030001 | Vulkan 1.3",
            1,
            0x710,
            &dir.join("iwm.sock"),
            b"12345678abcdef01",
        )
        .is_none());
        fs::remove_dir_all(&dir).unwrap();
    }
}
