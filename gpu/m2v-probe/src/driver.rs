use std::path::{Path, PathBuf};

use ash::{vk, Entry, StaticFn};
use libloading::Library;
use metal2vulkan_runtime::Instance;

use crate::Result;

#[cfg(target_os = "android")]
#[path = "hal.rs"]
mod hal;

pub(super) enum Driver {
    Loader(Option<PathBuf>),
    Direct {
        entry: Entry,
        // Rust drops fields in declaration order: close vk0 before dlclose.
        #[cfg(target_os = "android")]
        _hal: Option<hal::Device>,
        _library: Library,
    },
}

impl Driver {
    pub(super) fn open(path: Option<&Path>) -> Result<Self> {
        let Some(path) = path else {
            println!("driver: system Vulkan loader (offscreen)");
            return Ok(Self::Loader(None));
        };
        let path = path.canonicalize()?;
        // --driver explicitly selects a native Vulkan library. Its ABI is chosen
        // by exported entry points; its name is irrelevant. Never fall back to stock.
        let library = unsafe { Library::new(&path) }?;
        #[cfg(target_os = "android")]
        if let Some((device, entry)) = unsafe { hal::Device::open(&library) }? {
            println!("driver: {} (direct Android Vulkan HAL vk0)", path.display());
            return Ok(Self::Direct {
                entry,
                _hal: Some(device),
                _library: library,
            });
        }
        if let Ok(get) =
            unsafe { library.get::<vk::PFN_vkGetInstanceProcAddr>(b"vk_icdGetInstanceProcAddr\0") }
        {
            type Negotiate = unsafe extern "system" fn(*mut u32) -> vk::Result;
            if let Ok(negotiate) =
                unsafe { library.get::<Negotiate>(b"vk_icdNegotiateLoaderICDInterfaceVersion\0") }
            {
                // Interface 5 supports the Vulkan 1.1+ version contract. No WSI.
                let mut version = 5;
                unsafe { negotiate(&mut version) }.result()?;
                if version == 0 {
                    return Err("ICD does not implement interface 1 or later".into());
                }
            }
            println!("driver: {} (direct Vulkan ICD)", path.display());
            let entry = unsafe {
                Entry::from_static_fn(StaticFn {
                    get_instance_proc_addr: *get,
                })
            };
            return Ok(Self::Direct {
                entry,
                #[cfg(target_os = "android")]
                _hal: None,
                _library: library,
            });
        }
        if unsafe { library.get::<vk::PFN_vkGetInstanceProcAddr>(b"vkGetInstanceProcAddr\0") }
            .is_ok()
        {
            println!("driver: {} (Vulkan entry)", path.display());
            return Ok(Self::Loader(Some(path)));
        }
        Err(format!("{} has no supported Vulkan entry point", path.display()).into())
    }

    /// The caller keeps `self` alive through instance destruction and teardown.
    pub(super) unsafe fn instance(&self) -> Result<Instance> {
        Ok(match self {
            Self::Loader(path) => {
                unsafe { Instance::without_presentation(path.as_deref(), &[], &[]) }?
            }
            Self::Direct { entry, .. } => unsafe { Instance::from_offscreen_icd(entry.clone()) }?,
        })
    }
}
