//! Per-device, content-addressed shader artifacts and Vulkan pipeline cache data.
use sha2::{Digest, Sha256};
use std::{
    fs,
    io::{Read, Write},
    path::{Path, PathBuf},
    sync::atomic::{AtomicU64, Ordering},
};

pub type Key = [u8; 32];
pub fn key(parts: &[&[u8]]) -> Key {
    let mut h = Sha256::new();
    for part in parts {
        h.update((part.len() as u64).to_le_bytes());
        h.update(part);
    }
    h.finalize().into()
}
fn hex(bytes: &[u8]) -> String {
    bytes.iter().map(|b| format!("{b:02x}")).collect()
}

pub struct Cache(Option<PathBuf>);
impl Cache {
    pub fn new(device: &[u8], driver: &[u8], version: u32) -> Self {
        let root = std::env::var_os("IOSWINE_METAL_CACHE_DIR")
            .map(PathBuf::from)
            .or_else(|| {
                let base = std::env::var_os("XDG_CACHE_HOME")
                    .map(PathBuf::from)
                    .or_else(|| {
                        std::env::var_os("HOME").map(|h| PathBuf::from(h).join(".cache"))
                    })?;
                Some(base.join("ioswine-metal"))
            });
        // build.sh pins both frontends; change the namespace if compiler or wire semantics change.
        Self(root.map(|p| {
            p.join(format!(
                "iwm2-1-{}-{}-{version:x}",
                hex(device),
                hex(driver)
            ))
        }))
    }
    pub fn directory(&self) -> Option<&Path> {
        self.0.as_deref()
    }
    pub fn load(&self, kind: &str, key: &Key) -> Option<Vec<u8>> {
        let path = self.0.as_ref()?.join(format!("{}.{kind}", hex(key)));
        let mut f = fs::File::open(path).ok()?;
        let size = usize::try_from(f.metadata().ok()?.len()).ok()?;
        if !(32..=crate::MAX).contains(&size) {
            return None;
        }
        let mut sum = [0; 32];
        f.read_exact(&mut sum).ok()?;
        let mut data = vec![0; size - 32];
        f.read_exact(&mut data).ok()?;
        if sum != self::key(&[key, kind.as_bytes(), &data]) {
            return None;
        }
        Some(data)
    }
    pub fn save(&self, kind: &str, key: &Key, data: &[u8]) {
        static SERIAL: AtomicU64 = AtomicU64::new(0);
        let Some(dir) = &self.0 else { return };
        if data.len() > crate::MAX - 32 || fs::create_dir_all(dir).is_err() {
            return;
        }
        let tmp = dir.join(format!(
            ".tmp-{}-{}",
            std::process::id(),
            SERIAL.fetch_add(1, Ordering::Relaxed)
        ));
        let Ok(mut f) = fs::File::create_new(&tmp) else {
            return;
        };
        let result = f
            .write_all(&self::key(&[key, kind.as_bytes(), data]))
            .and_then(|()| f.write_all(data))
            .and_then(|()| fs::rename(&tmp, dir.join(format!("{}.{kind}", hex(key)))));
        if result.is_err() {
            let _ = fs::remove_file(tmp);
        } else {
            trim(dir);
        }
    }
}

// Limit this device/driver namespace to 128 MiB / 512 artifacts. Readers open
// before loading; racing eviction or replacement just means a later cache miss.
fn trim(dir: &Path) {
    let Ok(entries) = fs::read_dir(dir) else {
        return;
    };
    let mut files = Vec::new();
    let mut total = 0;
    for entry in entries.flatten() {
        let path = entry.path();
        if !matches!(
            path.extension().and_then(|s| s.to_str()),
            Some("msl" | "air" | "vk")
        ) {
            continue;
        }
        let Ok(meta) = entry.metadata() else { continue };
        total += meta.len();
        files.push((
            meta.modified().unwrap_or(std::time::UNIX_EPOCH),
            meta.len(),
            path,
        ));
    }
    files.sort_unstable_by_key(|f| f.0);
    let mut count = files.len();
    for (_, n, path) in files {
        if total <= 128 << 20 && count <= 512 {
            break;
        }
        if fs::remove_file(path).is_ok() {
            total -= n;
            count -= 1;
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn corrupt_or_wrong_key_is_a_miss() {
        let dir = PathBuf::from(env!("OUT_DIR")).join(format!("test-cache-{}", std::process::id()));
        let cache = Cache(Some(dir.clone()));
        let k = key(&[b"vertex", b"fragment"]);
        cache.save("vk", &k, b"test pipeline");
        assert_eq!(
            cache.load("vk", &k).as_deref(),
            Some(b"test pipeline".as_slice())
        );
        let f = dir.join(format!("{}.vk", hex(&k)));
        let other = key(&[b"vertexfragment"]);
        fs::copy(&f, dir.join(format!("{}.vk", hex(&other)))).unwrap();
        assert!(cache.load("vk", &other).is_none());
        fs::write(f, b"bad").unwrap();
        assert!(cache.load("vk", &k).is_none());
        fs::remove_dir_all(dir).unwrap();
    }
}
