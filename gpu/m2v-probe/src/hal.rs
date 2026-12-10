//! Android's LP64 hw_module_t prefix and hwvulkan_device_t 0.1 ABI. Some KGSL
//! Turnip distributions export only HMI, not the desktop ICD entry points.
use std::{
    ffi::{c_char, CStr},
    ptr,
};

use ash::{vk, Entry, StaticFn};
use libloading::Library;

use crate::Result;

#[repr(C)]
struct Module {
    tag: u32,
    api: u16,
    hal_api: u16,
    id: *const c_char,
    name: *const c_char,
    author: *const c_char,
    methods: *const Methods,
}

#[repr(C)]
struct Methods {
    open: unsafe extern "C" fn(*const Module, *const c_char, *mut *mut CommonDevice) -> i32,
}

#[repr(C)]
struct CommonDevice {
    tag: u32,
    version: u32,
    module: *const Module,
    reserved: [usize; 12],
    close: Option<unsafe extern "C" fn(*mut CommonDevice) -> i32>,
}

#[repr(C)]
struct VulkanDevice {
    common: CommonDevice,
    enumerate: vk::PFN_vkEnumerateInstanceExtensionProperties,
    create: vk::PFN_vkCreateInstance,
    get: vk::PFN_vkGetInstanceProcAddr,
}

pub(crate) struct Device(*mut CommonDevice);

impl Device {
    /// The caller provides a Vulkan HAL and keeps its DSO alive past this handle.
    pub(super) unsafe fn open(library: &Library) -> Result<Option<(Self, Entry)>> {
        let Ok(symbol) = (unsafe { library.get::<*const Module>(b"HMI\0") }) else {
            return Ok(None);
        };
        let module = unsafe { &**symbol };
        if module.tag != u32::from_be_bytes(*b"HWMT")
            || module.api != 1
            || module.id.is_null()
            || unsafe { CStr::from_ptr(module.id) } != c"vulkan"
            || module.methods.is_null()
        {
            return Err("HMI is not an Android Vulkan HAL module 0.1".into());
        }
        let mut raw = ptr::null_mut();
        let rc = unsafe { ((*module.methods).open)(module, c"vk0".as_ptr(), &mut raw) };
        if rc != 0 || raw.is_null() {
            return Err(format!("HAL open(vk0) failed: {rc}").into());
        }
        let owner = Self(raw);
        if unsafe { (*raw).tag != u32::from_be_bytes(*b"HWDT") || (*raw).version != 0x10000 } {
            return Err("unsupported Android Vulkan HAL device header".into());
        }
        let vk = unsafe { &*raw.cast::<VulkanDevice>() };
        let entry = unsafe {
            Entry::from_static_fn(StaticFn {
                get_instance_proc_addr: vk.get,
            })
        };
        // The HAL supplies these globals directly, independently of its GIPA.
        let mut v10 = entry.fp_v1_0().clone();
        v10.create_instance = vk.create;
        v10.enumerate_instance_extension_properties = vk.enumerate;
        let entry = Entry::from_parts_1_1(entry.static_fn().clone(), v10, entry.fp_v1_1().clone());
        Ok(Some((owner, entry)))
    }
}

impl Drop for Device {
    fn drop(&mut self) {
        if let Some(close) = unsafe { (*self.0).close } {
            unsafe { close(self.0) };
        }
    }
}
