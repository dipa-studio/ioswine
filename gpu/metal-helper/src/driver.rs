use crate::Result;
use ash::{vk, Entry, StaticFn};
use libloading::Library;

pub struct Driver {
    pub entry: Entry,
    #[cfg(target_os = "android")]
    _hal: Option<crate::hal::Device>,
    // Drop vk0 before closing the DSO handle.
    _library: Option<Library>,
}

impl Driver {
    pub unsafe fn open() -> Result<Self> {
        let Some(path) = std::env::var_os("IOSWINE_VULKAN_HAL") else {
            return Ok(Self {
                entry: Entry::load()?,
                #[cfg(target_os = "android")]
                _hal: None,
                _library: None,
            });
        };
        let path = std::fs::canonicalize(path)?;
        let library = Library::new(&path)?;
        #[cfg(target_os = "android")]
        if let Some((hal, entry)) = crate::hal::Device::open(&library)? {
            eprintln!("direct Android Vulkan HAL vk0: {}", path.display());
            return Ok(Self {
                entry,
                _hal: Some(hal),
                _library: Some(library),
            });
        }
        let get = library.get::<vk::PFN_vkGetInstanceProcAddr>(b"vk_icdGetInstanceProcAddr\0")?;
        type Negotiate = unsafe extern "system" fn(*mut u32) -> vk::Result;
        if let Ok(negotiate) =
            library.get::<Negotiate>(b"vk_icdNegotiateLoaderICDInterfaceVersion\0")
        {
            let mut version = 5;
            negotiate(&mut version).result()?;
            if version == 0 {
                return Err("unsupported Vulkan ICD interface".into());
            }
        }
        eprintln!("direct Vulkan ICD: {}", path.display());
        Ok(Self {
            entry: Entry::from_static_fn(StaticFn {
                get_instance_proc_addr: *get,
            }),
            #[cfg(target_os = "android")]
            _hal: None,
            _library: Some(library),
        })
    }
}
