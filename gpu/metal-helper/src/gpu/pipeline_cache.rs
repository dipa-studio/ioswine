//! One cache per session device. Only cache data, never Vulkan handles, crosses sessions.
use super::*;
use crate::cache::key;
use std::{
    cell::Cell,
    ffi::OsString,
    fs::{self, File, OpenOptions},
    io::{self, Read, Write},
    os::{
        fd::AsRawFd,
        unix::fs::{DirBuilderExt, MetadataExt, OpenOptionsExt},
    },
    path::{Path, PathBuf},
    sync::atomic::{AtomicU64, Ordering},
};

const MAX_FILE: usize = 16 << 20;
const CHECKSUM: usize = 32;

struct DirLock(i32);
impl Drop for DirLock {
    fn drop(&mut self) {
        unsafe {
            libc::flock(self.0, libc::LOCK_UN);
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum FlushOutcome {
    Clean,
    Persisted,
    Contended,
    Failed,
}

struct Store {
    // Pin the destination directory for reads, temp creation, and rename.
    dir: File,
    name: OsString,
    header: [u8; 32],
    driver_uuid: [u8; 16],
    device_uuid: [u8; 16],
    version: u32,
    known: Cell<Option<[u8; CHECKSUM]>>,
}
impl Store {
    fn open(
        path: &Path,
        p: &vk::PhysicalDeviceProperties,
        id: &vk::PhysicalDeviceIDProperties,
    ) -> io::Result<Self> {
        let parent = path
            .parent()
            .filter(|s| !s.as_os_str().is_empty())
            .unwrap_or(Path::new("."));
        let name = path.file_name().ok_or(io::ErrorKind::InvalidInput)?.into();
        fs::DirBuilder::new()
            .recursive(true)
            .mode(0o700)
            .create(parent)?;
        let dir = OpenOptions::new()
            .read(true)
            .custom_flags(libc::O_DIRECTORY | libc::O_NOFOLLOW)
            .open(parent)?;
        let meta = dir.metadata()?;
        if meta.uid() != unsafe { libc::geteuid() } || meta.mode() & 0o022 != 0 {
            return Err(io::ErrorKind::PermissionDenied.into());
        }
        let mut header = [0; 32];
        for (dst, n) in header
            .chunks_exact_mut(4)
            .zip([32u32, 1, p.vendor_id, p.device_id])
        {
            dst.copy_from_slice(&n.to_le_bytes());
        }
        header[16..].copy_from_slice(&p.pipeline_cache_uuid);
        Ok(Self {
            dir,
            name,
            header,
            driver_uuid: id.driver_uuid,
            device_uuid: id.device_uuid,
            version: p.driver_version,
            known: Cell::new(None),
        })
    }
    fn directory(&self) -> PathBuf {
        format!("/proc/self/fd/{}", self.dir.as_raw_fd()).into()
    }
    fn lock(&self, blocking: bool) -> io::Result<Option<DirLock>> {
        let fd = self.dir.as_raw_fd();
        let op = if blocking {
            libc::LOCK_EX
        } else {
            libc::LOCK_EX | libc::LOCK_NB
        };
        loop {
            if unsafe { libc::flock(fd, op) } == 0 {
                return Ok(Some(DirLock(fd)));
            }
            let err = io::Error::last_os_error();
            if err.kind() == io::ErrorKind::Interrupted {
                continue;
            }
            if !blocking && err.kind() == io::ErrorKind::WouldBlock {
                return Ok(None);
            }
            return Err(err);
        }
    }
    fn sum(&self, data: &[u8]) -> [u8; CHECKSUM] {
        key(&[
            b"IW pipeline cache v2",
            &self.version.to_le_bytes(),
            &self.driver_uuid,
            &self.device_uuid,
            data,
        ])
    }
    fn load(&self) -> Option<([u8; CHECKSUM], Vec<u8>)> {
        let mut file = OpenOptions::new()
            .read(true)
            .custom_flags(libc::O_NOFOLLOW | libc::O_NONBLOCK)
            .open(self.directory().join(&self.name))
            .ok()?;
        let m = file.metadata().ok()?;
        if !m.is_file()
            || m.uid() != unsafe { libc::geteuid() }
            || m.mode() & 0o7777 != 0o600
            || !((CHECKSUM + self.header.len()) as u64..=MAX_FILE as u64).contains(&m.len())
        {
            return None;
        }
        let mut sum = [0; CHECKSUM];
        file.read_exact(&mut sum).ok()?;
        let mut data = vec![0; m.len() as usize - CHECKSUM];
        file.read_exact(&mut data).ok()?;
        (data.starts_with(&self.header) && self.sum(&data) == sum).then_some((sum, data))
    }
    fn save(&self, data: &[u8], sum: [u8; CHECKSUM]) -> io::Result<()> {
        if data.len() > MAX_FILE - CHECKSUM || !data.starts_with(&self.header) {
            return Err(io::ErrorKind::InvalidData.into());
        }
        static SERIAL: AtomicU64 = AtomicU64::new(0);
        let dir = self.directory();
        let tmp = dir.join(format!(
            ".iwvk-{}-{}.tmp",
            std::process::id(),
            SERIAL.fetch_add(1, Ordering::Relaxed)
        ));
        let mut file = OpenOptions::new()
            .write(true)
            .create_new(true)
            .mode(0o600)
            .open(&tmp)?;
        let result = file
            .write_all(&sum)
            .and_then(|_| file.write_all(data))
            .and_then(|_| fs::rename(&tmp, dir.join(&self.name)));
        if result.is_err() {
            let _ = fs::remove_file(tmp);
        } else {
            self.known.set(Some(sum));
        }
        result
    }
}

pub(super) struct PipelineCache {
    pub handle: vk::PipelineCache,
    store: Option<Store>,
    pub dirty: Cell<bool>,
}
impl PipelineCache {
    pub unsafe fn new(
        device: &Device,
        p: &vk::PhysicalDeviceProperties,
        id: &vk::PhysicalDeviceIDProperties,
        dir: Option<&Path>,
    ) -> Self {
        let t0 = std::time::Instant::now();
        let drv4 = u32::from_le_bytes(id.driver_uuid[..4].try_into().unwrap());
        let uuid4 = u32::from_le_bytes(p.pipeline_cache_uuid[..4].try_into().unwrap());
        let path = std::env::var_os("IOSWINE_VK_PIPELINE_CACHE")
            .map(PathBuf::from)
            .or_else(|| {
                dir.map(|dir| {
                    dir.join(format!(
                        "pipeline-{:x}-{:x}-{:x}-{drv4:08x}-{uuid4:08x}.bin",
                        p.vendor_id, p.device_id, p.driver_version
                    ))
                })
            });
        let store = path.and_then(|path| Store::open(&path, p, id).ok());
        let mut loaded_bytes = 0usize;
        let cached = store.as_ref().and_then(|store| {
            let (sum, data) = store.load()?;
            let len = data.len();
            let cache = device
                .create_pipeline_cache(
                    &vk::PipelineCacheCreateInfo::default().initial_data(&data),
                    None,
                )
                .ok()?;
            store.known.set(Some(sum));
            loaded_bytes = len;
            Some(cache)
        });
        if store.is_some() {
            let load_us = t0.elapsed().as_micros() as u64;
            if cached.is_some() {
                eprintln!("cache hit: Vulkan pipeline data");
            }
            eprintln!(
                "[iwm-vkcache] load hit={} bytes={} load_us={}",
                u8::from(cached.is_some()),
                loaded_bytes,
                load_us
            );
        }
        let handle = cached
            .or_else(|| {
                device
                    .create_pipeline_cache(&vk::PipelineCacheCreateInfo::default(), None)
                    .ok()
            })
            .unwrap_or_default();
        Self {
            handle,
            store,
            dirty: Cell::new(false),
        }
    }
    #[cfg(any(target_os = "android", test))]
    fn is_dirty(&self) -> bool {
        self.dirty.get() && self.handle != vk::PipelineCache::null() && self.store.is_some()
    }
    pub unsafe fn flush(&self, device: &Device) {
        let _ = self.flush_inner(device, true);
    }
    #[cfg(any(target_os = "android", test))]
    unsafe fn try_flush(&self, device: &Device) -> FlushOutcome {
        self.flush_inner(device, false)
    }
    unsafe fn flush_inner(&self, device: &Device, blocking: bool) -> FlushOutcome {
        if !self.dirty.get() {
            return FlushOutcome::Clean;
        }
        if self.handle == vk::PipelineCache::null() {
            self.dirty.set(false);
            return FlushOutcome::Clean;
        }
        let Some(store) = &self.store else {
            self.dirty.set(false);
            return FlushOutcome::Clean;
        };
        let t0 = std::time::Instant::now();
        // Distinct CA and Metal sessions can compile concurrently. Merge the
        // last writer's valid snapshot before replacing it under the same lock.
        let _lock = match store.lock(blocking) {
            Ok(Some(lock)) => lock,
            Ok(None) => return FlushOutcome::Contended,
            Err(_) => return FlushOutcome::Failed,
        };
        if let Some((sum, data)) = store.load() {
            if Some(sum) != store.known.get() {
                if let Ok(other) = device.create_pipeline_cache(
                    &vk::PipelineCacheCreateInfo::default().initial_data(&data),
                    None,
                ) {
                    let merged = device.merge_pipeline_caches(self.handle, &[other]);
                    device.destroy_pipeline_cache(other, None);
                    if merged.is_err() {
                        return FlushOutcome::Failed;
                    }
                    store.known.set(Some(sum));
                }
            }
        } else {
            store.known.set(None);
        }
        // Bound the allocation as well as the file; ash's Vec convenience function has no cap.
        let get = device.fp_v1_0().get_pipeline_cache_data;
        let mut size = 0;
        if get(
            device.handle(),
            self.handle,
            &mut size,
            std::ptr::null_mut(),
        ) != vk::Result::SUCCESS
        {
            return FlushOutcome::Failed;
        }
        if size > MAX_FILE - CHECKSUM {
            // Permanent cap violation; do not keep retrying on idle ticks.
            self.dirty.set(false);
            return FlushOutcome::Failed;
        }
        let mut data = vec![0; size];
        if get(
            device.handle(),
            self.handle,
            &mut size,
            data.as_mut_ptr().cast(),
        ) != vk::Result::SUCCESS
        {
            return FlushOutcome::Failed;
        }
        data.truncate(size);
        let sum = store.sum(&data);
        if store.known.get() == Some(sum) {
            self.dirty.set(false);
            return FlushOutcome::Persisted;
        }
        if store.save(&data, sum).is_ok() {
            self.dirty.set(false);
            let flush_us = t0.elapsed().as_micros() as u64;
            eprintln!(
                "[iwm-vkcache] flush bytes={} flush_us={}",
                data.len(),
                flush_us
            );
            FlushOutcome::Persisted
        } else {
            // Retain dirty on write failure so a later idle tick or teardown can retry.
            FlushOutcome::Failed
        }
    }
}

#[cfg(any(target_os = "android", test))]
impl super::Gpu {
    pub(crate) fn pipeline_cache_dirty(&self) -> bool {
        self.pipelines.is_dirty()
    }
    pub(crate) fn try_flush_pipeline_cache(&self) -> bool {
        matches!(
            unsafe { self.pipelines.try_flush(&self.device) },
            FlushOutcome::Clean | FlushOutcome::Persisted
        )
    }
}

pub(super) unsafe fn painter(g: &Gpu, fmt: vk::Format) -> Result<scene::Painter> {
    let painter = scene::Painter::new_with_cache(&g.device, g.mem, fmt, g.pipelines.handle)?;
    g.pipelines.dirty.set(true);
    Ok(painter)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::os::unix::fs::{symlink, PermissionsExt};

    fn fixture(
        name: &str,
    ) -> (
        PathBuf,
        vk::PhysicalDeviceProperties,
        vk::PhysicalDeviceIDProperties<'static>,
        Store,
        Vec<u8>,
    ) {
        let dir =
            Path::new(env!("OUT_DIR")).join(format!("pipeline-{name}-{}", std::process::id()));
        let p = vk::PhysicalDeviceProperties {
            vendor_id: 7,
            device_id: 8,
            driver_version: 9,
            pipeline_cache_uuid: [42; 16],
            ..Default::default()
        };
        let id = vk::PhysicalDeviceIDProperties {
            driver_uuid: [0x11; 16],
            device_uuid: [0x22; 16],
            ..Default::default()
        };
        let store = Store::open(&dir.join("cache"), &p, &id).unwrap();
        let mut data = store.header.to_vec();
        data.extend_from_slice(b"opaque driver data");
        (dir, p, id, store, data)
    }

    #[test]
    fn validates_vulkan_header_uuid_and_driver_version() {
        let (dir, mut props, id, store, data) = fixture("header");
        for offset in [0, 4, 8, 12, 16, 31] {
            let mut bad = data.clone();
            bad[offset] ^= 1;
            // Correct checksum, incompatible Vulkan data.
            let mut bytes = store.sum(&bad).to_vec();
            bytes.extend_from_slice(&bad);
            store.save(&data, store.sum(&data)).unwrap();
            fs::write(dir.join("cache"), bytes).unwrap();
            assert!(store.load().is_none());
        }
        store.save(&data, store.sum(&data)).unwrap();
        props.driver_version += 1;
        assert!(Store::open(&dir.join("cache"), &props, &id)
            .unwrap()
            .load()
            .is_none());
        fs::remove_dir_all(dir).unwrap();
    }

    #[test]
    fn driver_uuid_and_device_uuid_invalidate_cache() {
        let (dir, props, id, store, data) = fixture("id-uuid");
        store.save(&data, store.sum(&data)).unwrap();
        assert_eq!(store.load().unwrap().1, data);

        let mut bad_driver = id;
        bad_driver.driver_uuid[0] ^= 1;
        assert!(Store::open(&dir.join("cache"), &props, &bad_driver)
            .unwrap()
            .load()
            .is_none());

        let mut bad_device = id;
        bad_device.device_uuid[15] ^= 1;
        assert!(Store::open(&dir.join("cache"), &props, &bad_device)
            .unwrap()
            .load()
            .is_none());

        fs::remove_dir_all(dir).unwrap();
    }
    #[test]
    fn rejects_corruption_oversize_and_nonprivate_files() {
        let (dir, _, _, store, data) = fixture("corrupt");
        let path = dir.join("cache");
        store.save(&data, store.sum(&data)).unwrap();
        let mut bytes = fs::read(&path).unwrap();
        *bytes.last_mut().unwrap() ^= 1;
        fs::write(&path, bytes).unwrap();
        assert!(store.load().is_none());
        File::options()
            .write(true)
            .open(&path)
            .unwrap()
            .set_len(MAX_FILE as u64 + 1)
            .unwrap();
        assert!(store.load().is_none());
        fs::write(&path, b"short").unwrap();
        assert!(store.load().is_none());
        store.save(&data, store.sum(&data)).unwrap();
        fs::set_permissions(&path, fs::Permissions::from_mode(0o644)).unwrap();
        assert!(store.load().is_none());
        fs::set_permissions(&path, fs::Permissions::from_mode(0o600)).unwrap();
        fs::rename(&path, dir.join("real")).unwrap();
        symlink("real", &path).unwrap();
        assert!(store.load().is_none());
        fs::remove_dir_all(dir).unwrap();
    }
    #[test]
    fn atomic_private_roundtrip_and_failed_replace() {
        let (dir, _, _, store, mut data) = fixture("roundtrip");
        let path = dir.join("cache");
        store.save(&data, store.sum(&data)).unwrap();
        assert_eq!(store.load().unwrap().1, data);
        assert_eq!(path.metadata().unwrap().mode() & 0o777, 0o600);
        let mut old = File::open(&path).unwrap();
        let expected = fs::read(&path).unwrap();
        data.push(9);
        store.save(&data, store.sum(&data)).unwrap();
        assert_eq!(store.load().unwrap().1, data);
        let mut still_old = Vec::new();
        old.read_to_end(&mut still_old).unwrap();
        assert_eq!(still_old, expected);
        fs::remove_file(&path).unwrap();
        fs::create_dir(&path).unwrap();
        assert!(store.save(&data, store.sum(&data)).is_err());
        assert_eq!(fs::read_dir(&dir).unwrap().count(), 1);
        fs::remove_dir_all(dir).unwrap();
    }

    #[test]
    fn try_flush_retains_dirty_on_flock_contention_and_write_failure() {
        let gpu = Gpu::open().unwrap();
        let dir = Path::new(env!("OUT_DIR"))
            .join(format!("pipeline-trylock-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        let path = dir.join("pipeline.vkcache");
        let mut id = vk::PhysicalDeviceIDProperties::default();
        let mut props2 = vk::PhysicalDeviceProperties2::default().push_next(&mut id);
        unsafe {
            gpu._instance
                .0
                .get_physical_device_properties2(gpu.physical, &mut props2);
        }
        let store = Store::open(&path, &props2.properties, &id).unwrap();
        let handle = unsafe {
            gpu.device
                .create_pipeline_cache(&vk::PipelineCacheCreateInfo::default(), None)
                .unwrap()
        };
        let cache = PipelineCache {
            handle,
            store: Some(store),
            dirty: Cell::new(true),
        };

        // Hold an exclusive flock on a distinct open file description of the cache dir.
        let contender = OpenOptions::new()
            .read(true)
            .custom_flags(libc::O_DIRECTORY | libc::O_NOFOLLOW)
            .open(&dir)
            .unwrap();
        assert_eq!(unsafe { libc::flock(contender.as_raw_fd(), libc::LOCK_EX) }, 0);

        let t0 = std::time::Instant::now();
        assert_eq!(unsafe { cache.try_flush(&gpu.device) }, FlushOutcome::Contended);
        assert!(
            t0.elapsed() < std::time::Duration::from_millis(200),
            "try_flush blocked on contended flock"
        );
        assert!(cache.dirty.get());
        assert!(cache.is_dirty());
        assert!(!path.exists());

        // Release contender lock; provoke a write failure by placing a directory at the target.
        drop(contender);
        fs::create_dir(&path).unwrap();
        assert_eq!(unsafe { cache.try_flush(&gpu.device) }, FlushOutcome::Failed);
        assert!(cache.dirty.get());
        assert!(cache.is_dirty());
        fs::remove_dir(&path).unwrap();

        // Uncontended and writable: persists cleanly and clears dirty.
        assert_eq!(unsafe { cache.try_flush(&gpu.device) }, FlushOutcome::Persisted);
        assert!(!cache.dirty.get());
        assert!(!cache.is_dirty());
        assert!(path.is_file());
        assert!(cache.store.as_ref().unwrap().load().is_some());
        assert_eq!(unsafe { cache.try_flush(&gpu.device) }, FlushOutcome::Clean);

        // Explicit blocking flush still persists after marking dirty again.
        fs::remove_file(&path).unwrap();
        cache.store.as_ref().unwrap().known.set(None);
        cache.dirty.set(true);
        unsafe { cache.flush(&gpu.device) };
        assert!(!cache.dirty.get());
        assert!(path.is_file());

        unsafe {
            gpu.device.destroy_pipeline_cache(handle, None);
        }
        fs::remove_dir_all(dir).unwrap();
    }
}
