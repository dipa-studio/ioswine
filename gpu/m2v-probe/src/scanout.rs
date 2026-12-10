//! Query the graphics driver that will render the Android buffer, without a window.
use std::ffi::CStr;

use ash::{vk, Instance};

use crate::Result;

pub(super) fn check(instance: &Instance, physical: vk::PhysicalDevice, api: u32) -> Result<bool> {
    if api < vk::API_VERSION_1_1 {
        println!("scanout queries need Vulkan 1.1");
        return Ok(false);
    }
    let extensions = unsafe { instance.enumerate_device_extension_properties(physical)? };
    let has = |name: &CStr| {
        extensions
            .iter()
            .any(|p| p.extension_name_as_c_str() == Ok(name))
    };
    let ahb = has(ash::android::external_memory_android_hardware_buffer::NAME);
    let foreign = has(ash::ext::queue_family_foreign::NAME);
    let semaphore_fd = has(ash::khr::external_semaphore_fd::NAME);
    println!("scanout extensions: AHardwareBuffer={ahb} foreign_queue={foreign} semaphore_fd={semaphore_fd}");
    let sync_fd = vk::ExternalSemaphoreHandleTypeFlags::SYNC_FD;
    let mut sync = vk::ExternalSemaphoreProperties::default();
    unsafe {
        instance.get_physical_device_external_semaphore_properties(
            physical,
            &vk::PhysicalDeviceExternalSemaphoreInfo::default().handle_type(sync_fd),
            &mut sync,
        );
    }
    let sync_features = sync.external_semaphore_features;
    let import = sync_features.contains(vk::ExternalSemaphoreFeatureFlags::IMPORTABLE);
    let export = sync_features.contains(vk::ExternalSemaphoreFeatureFlags::EXPORTABLE);
    println!("scanout semaphore SYNC_FD: import={import} export={export}");
    if !ahb {
        return Ok(false);
    }

    let handle = vk::ExternalMemoryHandleTypeFlags::ANDROID_HARDWARE_BUFFER_ANDROID;
    let mut rgba_importable = false;
    for (name, format) in [
        ("RGBA8", vk::Format::R8G8B8A8_UNORM),
        ("BGRA8", vk::Format::B8G8R8A8_UNORM),
    ] {
        let mut external = vk::PhysicalDeviceExternalImageFormatInfo::default().handle_type(handle);
        let info = vk::PhysicalDeviceImageFormatInfo2::default()
            .format(format)
            .ty(vk::ImageType::TYPE_2D)
            .tiling(vk::ImageTiling::OPTIMAL)
            .usage(vk::ImageUsageFlags::COLOR_ATTACHMENT | vk::ImageUsageFlags::SAMPLED)
            .push_next(&mut external);
        let mut ahb_usage = vk::AndroidHardwareBufferUsageANDROID::default();
        let mut external_props = vk::ExternalImageFormatProperties::default();
        let mut output = vk::ImageFormatProperties2::default()
            .push_next(&mut ahb_usage)
            .push_next(&mut external_props);
        let result = unsafe {
            instance.get_physical_device_image_format_properties2(physical, &info, &mut output)
        };
        if result == Err(vk::Result::ERROR_FORMAT_NOT_SUPPORTED) {
            println!("scanout {name}: unsupported for sampled color attachment");
            continue;
        }
        result?;
        let extent = output.image_format_properties.max_extent;
        let props = external_props.external_memory_properties;
        let import = props
            .external_memory_features
            .contains(vk::ExternalMemoryFeatureFlags::IMPORTABLE);
        let compatible = props.compatible_handle_types.contains(handle);
        println!(
            "scanout {name}: import={import} compatible={compatible} max={}x{} AHB_usage={:#x}",
            extent.width, extent.height, ahb_usage.android_hardware_buffer_usage
        );
        // IWC1's receiver accepts RGBA; a BGRA-only driver cannot meet the contract.
        if format == vk::Format::R8G8B8A8_UNORM {
            rgba_importable = import && compatible && extent.width >= 1440 && extent.height >= 3200;
        }
    }
    // This is a capability check only; allocation, render, release and scanout are independent gates.
    Ok(rgba_importable
        && foreign
        && semaphore_fd
        && sync.compatible_handle_types.contains(sync_fd)
        && import
        && export)
}
