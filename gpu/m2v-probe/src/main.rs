use std::{
    env,
    error::Error,
    path::{Path, PathBuf},
    process::ExitCode,
    time::Duration,
};

use ash::vk;
use metal2vulkan_runtime as rt;

mod census;
mod driver;
mod scanout;
mod subset;
mod workloads;

type Result<T> = std::result::Result<T, Box<dyn Error>>;
const USAGE: &str =
    "m2v-probe [--scanout-caps | --workload-only [--rgba-out <file>]] [--driver <Vulkan loader, ICD or Android HAL .so>] [--metallib <path>]";

fn missing(floor: rt::floor::BelowFloor) {
    println!("floor FAIL: {} missing", floor.missing.len());
    for item in floor.missing {
        println!("  missing: {item}");
    }
}

fn probe(
    instance: &rt::Instance,
    workload_only: bool,
    scanout_caps: bool,
    rgba_out: Option<&Path>,
) -> Result<ExitCode> {
    let mut passed = 0;
    let mut failed = false;
    let devices = instance.physical_devices()?;
    if devices.is_empty() {
        return Err("Vulkan enumerated no physical devices".into());
    }
    if rgba_out.is_some() && devices.len() != 1 {
        return Err("--rgba-out requires a driver exposing a single device".into());
    }
    for physical in devices {
        // The runtime enumerated this handle on this live instance.
        let vk = instance.raw().1;
        let props = unsafe { vk.get_physical_device_properties(physical.raw()) };
        let v = props.api_version;
        println!(
            "device: {} (vendor={:#06x} device={:#06x}) Vulkan {}.{}.{}",
            props.device_name_as_c_str()?.to_string_lossy(),
            props.vendor_id,
            props.device_id,
            vk::api_version_major(v),
            vk::api_version_minor(v),
            vk::api_version_patch(v)
        );
        if v >= vk::API_VERSION_1_2 {
            let mut driver = vk::PhysicalDeviceDriverProperties::default();
            let mut properties = vk::PhysicalDeviceProperties2::default().push_next(&mut driver);
            // DriverProperties is core in 1.2; both outputs live through this call.
            unsafe { vk.get_physical_device_properties2(physical.raw(), &mut properties) };
            println!(
                "  driver: {} info={:?}",
                driver.driver_name_as_c_str()?.to_string_lossy(),
                driver.driver_info_as_c_str()?.to_string_lossy()
            );
        }
        if scanout_caps {
            if scanout::check(vk, physical.raw(), v)? {
                println!("scanout capability queries PASS; allocation and display untested");
                passed += 1;
            } else {
                println!("scanout capability queries did not meet the Android buffer/fence requirements");
            }
            continue;
        }
        if workload_only {
            if v < vk::API_VERSION_1_2 {
                println!("workload REFUSED: upstream AIR translator needs Vulkan 1.2 (SPIR-V 1.5)");
                continue;
            }
            match subset::run(vk, physical.raw(), &props.limits, rgba_out) {
                Ok(()) => passed += 1,
                Err(e) => {
                    eprintln!("workload FAIL: {e}");
                    failed = true;
                }
            }
            continue;
        }
        if let Err(floor) = physical.check() {
            missing(floor);
            if v < rt::floor::VERSION {
                println!("  upstream stops at the version; Vulkan 1.3 feature/limit queries were not run");
                // Extension enumeration is a Vulkan 1.0 call, so these diagnostics
                // are available even on a driver too old for the runtime's full query.
                let listed = unsafe { vk.enumerate_device_extension_properties(physical.raw()) }?;
                for &ext in rt::floor::DEVICE_EXTENSIONS {
                    if ext != ash::khr::swapchain::NAME
                        && !listed
                            .iter()
                            .any(|p| p.extension_name_as_c_str() == Ok(ext))
                    {
                        println!("  also missing device extension: {}", ext.to_string_lossy());
                    }
                }
            }
            continue;
        }
        let device = match rt::Device::new(&physical, rt::DeviceOptions::default()) {
            Ok(device) => device,
            Err(rt::Error::BelowFloor(floor)) => {
                missing(floor);
                continue;
            }
            Err(e) => {
                eprintln!("device creation ERROR: {e}");
                failed = true;
                continue;
            }
        };
        println!("floor PASS (physical checks, buffer memory and descriptor layouts)");
        let library =
            rt::Library::from_air(include_bytes!(concat!(env!("OUT_DIR"), "/examples.air")))?;
        for (name, result) in [
            ("compute", workloads::compute(&device, &library)),
            ("render", workloads::render(&device, &library)),
        ] {
            if let Err(e) = result {
                eprintln!("{name} FAIL: {e}");
                failed = true;
            }
        }
        passed += 1;
    }
    Ok(if failed {
        ExitCode::FAILURE
    } else if passed == 0 {
        ExitCode::from(2)
    } else {
        ExitCode::SUCCESS
    })
}

fn run() -> Result<ExitCode> {
    let (mut driver, mut metallib, mut rgba_out) = (None, None, None);
    let mut workload_only = false;
    let mut scanout_caps = false;
    let mut args = env::args_os().skip(1);
    while let Some(arg) = args.next() {
        let dest = match arg.to_str() {
            Some("--scanout-caps") if !scanout_caps && !workload_only => {
                scanout_caps = true;
                continue;
            }
            Some("--workload-only") if !workload_only && !scanout_caps => {
                workload_only = true;
                continue;
            }
            Some("--driver") if driver.is_none() => &mut driver,
            Some("--metallib") if metallib.is_none() => &mut metallib,
            Some("--rgba-out") if rgba_out.is_none() => &mut rgba_out,
            Some("-h" | "--help") => {
                println!("{USAGE}");
                return Ok(ExitCode::SUCCESS);
            }
            _ => return Err(USAGE.into()),
        };
        *dest = Some(PathBuf::from(args.next().ok_or(USAGE)?));
    }
    if rgba_out.is_some() && !workload_only {
        return Err("--rgba-out requires --workload-only".into());
    }
    let census = metallib.as_deref().map(census::run).transpose();
    if let Err(e) = &census {
        eprintln!("metallib ERROR: {e}");
    }
    let driver = driver::Driver::open(driver.as_deref())?;
    // `driver` outlives `instance`, including all workers that used its DSO.
    let instance = unsafe { driver.instance() }?;
    if workload_only {
        println!("mode: fixed AIR workloads only; full runtime floor not tested");
    }
    let result = probe(&instance, workload_only, scanout_caps, rgba_out.as_deref());
    if !instance.wait_until_devices_torn_down(Duration::from_secs(15)) {
        // A worker still holds a function pointer. Do not unload its driver.
        eprintln!("runtime device teardown timed out");
        std::process::exit(1);
    }
    let exit = result?;
    Ok(if census.is_err() {
        ExitCode::FAILURE
    } else {
        exit
    })
}

fn main() -> ExitCode {
    run().unwrap_or_else(|e| {
        eprintln!("m2v-probe: {e}");
        ExitCode::FAILURE
    })
}
