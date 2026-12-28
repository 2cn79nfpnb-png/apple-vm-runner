// SPDX-License-Identifier: GPL-2.0-or-later
//! nvbridge — NVIDIA Vulkan/CUDA acceleration bridge for Reims vGPU.
//!
//! The Metal device inside a Reims arm64 macOS VM is backed by the host's
//! Vulkan GPU (`reims-graphics-pci`).  This tool:
//!   1. enumerates Vulkan devices and selects the discrete NVIDIA GPU
//!      (the same precedence Reims uses: discrete > integrated > other, then
//!      VRAM);
//!   2. prints the exact environment and `reims-ctl set` invocation that pins
//!      QEMU/Reims to that GPU, including the Apple M4 CPU model;
//!   3. optionally runs a CUDA driver-API compute microbenchmark (PTX JIT
//!      through libcuda, so no NVCC is required) to prove that the NVIDIA
//!      compute stack is live on the host;
//!
//! No NVIDIA library is linked at build time: Vulkan is loaded by `ash`, and
//! CUDA is opened with `libloading`, so this binary builds and runs on a host
//! without an NVIDIA driver (it then prints `available: false`).

use std::{
    ffi::{c_void, CStr, CString},
    process::Command,
    time::Instant,
};

use ash::vk;

const VERSION: &str = "0.1.0";
const NVIDIA_VENDOR: u32 = 0x10de;

#[derive(Clone, Debug)]
struct Gpu {
    index: usize,
    name: String,
    vendor_id: u32,
    device_id: u32,
    kind: String,
    api: String,
    driver: String,
    driver_id: u32,
    vram_mib: u64,
    pci: Option<String>,
    icd: Option<String>,
}

fn icd_list_separator() -> char {
    if cfg!(windows) { ';' } else { ':' }
}

fn nvidia_icd_path() -> Option<String> {
    if let Ok(p) = std::env::var("VK_ICD_FILENAMES").or_else(|_| std::env::var("VK_DRIVER_FILES")) {
        for piece in p.split(icd_list_separator()) {
            let low = piece.to_ascii_lowercase();
            if low.contains("nvidia") {
                return Some(piece.to_string());
            }
        }
    }
    #[cfg(target_os = "linux")]
    for p in [
        "/usr/share/vulkan/icd.d/nvidia_icd.json",
        "/etc/vulkan/icd.d/nvidia_icd.json",
        "/usr/share/vulkan/icd.d/nvidia_icd.x86_64.json",
        "/usr/share/vulkan/icd.d/nvidia_icd.json",
    ] {
        if std::path::Path::new(p).exists() {
            return Some(p.to_string());
        }
    }
    #[cfg(target_os = "windows")]
    if let Ok(pf) = std::env::var("ProgramFiles") {
        let p = format!("{pf}\\NVIDIA Corporation\\VulkanRT\\nvidia_icd.json");
        if std::path::Path::new(&p).exists() {
            return Some(p);
        }
    }
    None
}

fn driver_name(id: u32) -> String {
    // VkDriverId values from the Vulkan specification (ash::vk::DriverId).
    // Do not hand-number these: e.g. 4 is NVIDIA_PROPRIETARY, 13 is MESA_LLVMPIPE.
    use ash::vk::DriverId;
    let id = id as i32;
    if id == DriverId::NVIDIA_PROPRIETARY.as_raw() {
        "NVIDIA".into()
    } else if id == DriverId::AMD_PROPRIETARY.as_raw() {
        "AMD proprietary".into()
    } else if id == DriverId::MESA_RADV.as_raw() {
        "Mesa RADV".into()
    } else if id == DriverId::MESA_LLVMPIPE.as_raw() {
        "Mesa lavapipe".into()
    } else if id == DriverId::INTEL_PROPRIETARY_WINDOWS.as_raw()
        || id == DriverId::INTEL_OPEN_SOURCE_MESA.as_raw()
    {
        "Intel".into()
    } else if id == DriverId::MOLTENVK.as_raw() {
        "MoltenVK".into()
    } else {
        format!("driver-id-{id}")
    }
}

fn query_vulkan() -> Result<Vec<Gpu>, String> {
    let entry = unsafe { ash::Entry::load() }.map_err(|e| format!("Vulkan loader unavailable: {e}"))?;
    let app_name = CString::new("nvbridge").unwrap();
    let app = vk::ApplicationInfo::default()
        .application_name(app_name.as_c_str())
        .application_version(vk::make_api_version(0, 1, 0, 0))
        .api_version(vk::API_VERSION_1_2);
    let ci = vk::InstanceCreateInfo::default().application_info(&app);
    let instance = unsafe { entry.create_instance(&ci, None) }
        .map_err(|e| format!("vkCreateInstance failed: {e}"))?;

    let devices = unsafe { instance.enumerate_physical_devices() }
        .map_err(|e| format!("vkEnumeratePhysicalDevices failed: {e}"))?;

    let icd = nvidia_icd_path();
    let mut out = Vec::new();
    for (index, pd) in devices.into_iter().enumerate() {
        let props = unsafe { instance.get_physical_device_properties(pd) };
        let name = unsafe { CStr::from_ptr(props.device_name.as_ptr()) }
            .to_string_lossy()
            .trim_end_matches('\0')
            .to_string();
        let kind = match props.device_type {
            vk::PhysicalDeviceType::DISCRETE_GPU => "discrete",
            vk::PhysicalDeviceType::INTEGRATED_GPU => "integrated",
            vk::PhysicalDeviceType::VIRTUAL_GPU => "virtual",
            vk::PhysicalDeviceType::CPU => "cpu",
            _ => "other",
        }
        .to_string();

        // VK_KHR_driver_properties (core 1.2) where the loader/driver offers it.
        let mut driver_props = vk::PhysicalDeviceDriverProperties::default();
        let mut p2 = vk::PhysicalDeviceProperties2::default().push_next(&mut driver_props);
        unsafe { instance.get_physical_device_properties2(pd, &mut p2) };
        let drv_id = driver_props.driver_id.as_raw() as u32;
        let drv_name = unsafe { CStr::from_ptr(driver_props.driver_name.as_ptr()) }
            .to_string_lossy()
            .trim_end_matches('\0')
            .to_string();
        let drv_info = unsafe { CStr::from_ptr(driver_props.driver_info.as_ptr()) }
            .to_string_lossy()
            .trim_end_matches('\0')
            .to_string();
        let driver = if drv_name.is_empty() {
            driver_name(drv_id)
        } else if drv_info.is_empty() {
            format!("{drv_name} ({})", driver_name(drv_id))
        } else {
            format!("{drv_name} {} [{}]", drv_info, driver_name(drv_id))
        };

        let mut pci = None;
        let mut pci_props = vk::PhysicalDevicePCIBusInfoPropertiesEXT::default();
        let mut p2pci = vk::PhysicalDeviceProperties2::default().push_next(&mut pci_props);
        // Only query the PCI extension if it is advertised.
        let exts = unsafe { instance.enumerate_device_extension_properties(pd) }.unwrap_or_default();
        if exts.iter().any(|e| {
            unsafe { CStr::from_ptr(e.extension_name.as_ptr()) }
                .to_string_lossy()
                .trim_end_matches('\0')
                == "VK_EXT_pci_bus_info"
        }) {
            unsafe { instance.get_physical_device_properties2(pd, &mut p2pci) };
            pci = Some(format!(
                "{:04x}:{:02x}:{:02x}.{}",
                pci_props.pci_domain, pci_props.pci_bus, pci_props.pci_device, pci_props.pci_function
            ));
        }

        let mem = unsafe { instance.get_physical_device_memory_properties(pd) };
        let mut vram: u64 = 0;
        for i in 0..mem.memory_heap_count as usize {
            let h = mem.memory_heaps[i];
            if h.flags.contains(vk::MemoryHeapFlags::DEVICE_LOCAL) {
                vram = vram.max(h.size);
            }
        }

        let (maj, min, pat) = (
            vk::api_version_major(props.api_version),
            vk::api_version_minor(props.api_version),
            vk::api_version_patch(props.api_version),
        );
        out.push(Gpu {
            index,
            name,
            vendor_id: props.vendor_id,
            device_id: props.device_id,
            kind,
            api: format!("{maj}.{min}.{pat}"),
            driver,
            driver_id: drv_id,
            vram_mib: vram / (1024 * 1024),
            pci,
            icd: icd.clone(),
        });
    }
    Ok(out)
}

fn choose_nvidia(gpus: &[Gpu]) -> Option<&Gpu> {
    // Respect an explicit nvbridge override first, but never let it select a
    // non-NVIDIA device: callers treat any Some() result as NVIDIA.
    if let Ok(sel) = std::env::var("NVBRIDGE_GPU") {
        let sel = sel.trim().to_ascii_lowercase();
        if let Some(g) = gpus.iter().find(|g| {
            g.name.to_ascii_lowercase().contains(&sel)
                || format!("{:04x}:{:04x}", g.vendor_id, g.device_id) == sel
                || g.pci.as_deref().is_some_and(|p| p.eq_ignore_ascii_case(&sel))
        }) {
            if g.vendor_id == NVIDIA_VENDOR {
                return Some(g);
            }
            eprintln!(
                "nvbridge: NVBRIDGE_GPU={:?} matched non-NVIDIA device {:?} (vendor 0x{:04x}); ignoring",
                sel, g.name, g.vendor_id
            );
        }
    }
    gpus.iter()
        .filter(|g| g.vendor_id == NVIDIA_VENDOR)
        .max_by_key(|g| (g.kind == "discrete", g.vram_mib, g.api.len()))
}

fn print_probe() -> i32 {
    println!("nvbridge {VERSION}");
    println!("host: {} {}", std::env::consts::OS, std::env::consts::ARCH);
    match query_vulkan() {
        Ok(gpus) => {
            println!("vulkan_devices: {}", gpus.len());
            for g in &gpus {
                println!(
                    "  [{}] name={:?} vendor=0x{:04x} device=0x{:04x} type={} api={} vram_mib={} driver={:?} pci={}",
                    g.index,
                    g.name,
                    g.vendor_id,
                    g.device_id,
                    g.kind,
                    g.api,
                    g.vram_mib,
                    g.driver,
                    g.pci.as_deref().unwrap_or("-")
                );
            }
            if let Some(g) = choose_nvidia(&gpus) {
                println!("selected: [{}] {}", g.index, g.name);
                println!("selected_vendor_device: {:04x}:{:04x}", g.vendor_id, g.device_id);
                println!("MESA_VK_DEVICE_SELECT={:04x}:{:04x}", g.vendor_id, g.device_id);
                println!(
                    "VK_LOADER_DEVICE_SELECT=0x{:04x}:0x{:04x}",
                    g.vendor_id, g.device_id
                );
                if let Some(icd) = &g.icd {
                    println!("VK_DRIVER_FILES={icd}");
                }
                println!("nvidia_vulkan: available");
            } else {
                println!("selected: none (no Vulkan physical device with vendor 0x10de)");
                println!("nvidia_vulkan: unavailable");
            }
        }
        Err(e) => {
            println!("vulkan_devices: 0");
            println!("vulkan_error: {e}");
            println!("nvidia_vulkan: unavailable");
        }
    }
    print_cuda_status();
    0
}

fn print_cuda_status() {
    let cuda = Cuda::load();
    match cuda {
        Ok(c) => match c.count() {
            Ok(n) if n > 0 => {
                println!("cuda: available devices={n}");
                for i in 0..n.min(8) {
                    if let Ok(dev) = c.device_info(i) {
                        println!(
                            "  cuda[{}] name={:?} cc={}.{} vram_mib={}",
                            i,
                            dev.name,
                            dev.major,
                            dev.minor,
                            dev.vram_bytes / (1024 * 1024)
                        );
                    }
                }
            }
            Ok(_) => println!("cuda: unavailable (cuInit succeeded but no devices)"),
            Err(e) => println!("cuda: unavailable ({e})"),
        },
        Err(e) => println!("cuda: unavailable ({e})"),
    }
    if let Ok(out) = Command::new("nvidia-smi")
        .args([
            "--query-gpu=name,pci.bus_id,driver_version,memory.total",
            "--format=csv,noheader",
        ])
        .output()
    {
        if out.status.success() {
            for line in String::from_utf8_lossy(&out.stdout).lines() {
                println!("nvidia_smi: {}", line.trim());
            }
        }
    }
}

fn print_plan(vm: &str) -> i32 {
    let gpus = match query_vulkan() {
        Ok(g) => g,
        Err(e) => {
            eprintln!("nvbridge: {e}");
            return 1;
        }
    };
    let Some(g) = choose_nvidia(&gpus) else {
        eprintln!("nvbridge: no NVIDIA Vulkan GPU found; available:");
        for g in &gpus {
            eprintln!("  [{}] {} (0x{:04x}:0x{:04x}, {})", g.index, g.name, g.vendor_id, g.device_id, g.kind);
        }
        return 2;
    };
    let name_shell = g.name.replace('\'', "'\\''");
    println!("# nvbridge plan for VM {vm:?}");
    println!("# picked [{}] {} ({})", g.index, g.name, g.driver);
    println!("export MESA_VK_DEVICE_SELECT={:04x}:{:04x}", g.vendor_id, g.device_id);
    println!(
        "export VK_LOADER_DEVICE_SELECT=0x{:04x}:0x{:04x}",
        g.vendor_id, g.device_id
    );
    if let Some(icd) = &g.icd {
        println!("export VK_DRIVER_FILES={icd}");
    }
    println!();
    println!("# 1) Give the VM the NVIDIA GPU (Reims selects it by name; its Vulkan");
    println!("#    backend is the host RTX through reims-graphics-pci) and the M4 CPU:");
    let cpu = default_cpu();
    let mut cmd = format!(
        "reims-ctl set '{vm}' --gpu '{name_shell}' --extra-args '-cpu {cpu}' --env MESA_VK_DEVICE_SELECT={:04x}:{:04x} --env VK_LOADER_DEVICE_SELECT=0x{:04x}:0x{:04x}",
        g.vendor_id, g.device_id, g.vendor_id, g.device_id
    );
    if let Some(icd) = &g.icd {
        cmd.push_str(&format!(" --env VK_DRIVER_FILES={icd}"));
    }
    println!("{cmd}");
    println!();
    println!("# 2) Prove host compute acceleration (PTX JIT via libcuda):");
    println!("nvbridge cuda-bench");
    println!();
    println!("# 3) Start and verify inside macOS:");
    println!("reims-ctl start '{vm}'");
    0
}


// ---------------------------------------------------------------------------
// `apply`: write the NVIDIA selection + Apple M4 CPU into a Reims VM.
// ---------------------------------------------------------------------------

fn default_cpu() -> &'static str {
    // x86-64 hosts translate the Apple M4 TCG model. arm64 hosts use hardware
    // virtualization (Apple HVF / Linux KVM), whose `-cpu host` is the real
    // Apple Silicon or server ARM core and runs at native speed; asking KVM/HVF
    // for the TCG-only apple-m4 model would be refused.
    if std::env::consts::ARCH == "x86_64" { "apple-m4" } else { "host" }
}

fn cpu_extra_args(cpu: &str) -> String {
    format!("-cpu {cpu}")
}

fn reims_set_args(vm: &str, g: &Gpu, cpu: &str) -> Vec<String> {
    let mut args = vec![
        "set".to_string(),
        vm.to_string(),
        "--gpu".to_string(),
        g.name.clone(),
        "--extra-args".to_string(),
        cpu_extra_args(cpu),
        "--env".to_string(),
        format!("MESA_VK_DEVICE_SELECT={:04x}:{:04x}", g.vendor_id, g.device_id),
        "--env".to_string(),
        format!("VK_LOADER_DEVICE_SELECT=0x{:04x}:0x{:04x}", g.vendor_id, g.device_id),
    ];
    if let Some(icd) = &g.icd {
        args.push("--env".to_string());
        args.push(format!("VK_DRIVER_FILES={icd}"));
    }
    args
}

fn find_nvidia() -> Result<Gpu, i32> {
    let gpus = match query_vulkan() {
        Ok(g) => g,
        Err(e) => {
            eprintln!("nvbridge: {e}");
            return Err(1);
        }
    };
    match choose_nvidia(&gpus) {
        Some(g) => Ok(g.clone()),
        None => {
            eprintln!("nvbridge: no NVIDIA Vulkan GPU found; available:");
            for g in &gpus {
                eprintln!(
                    "  [{}] {} (0x{:04x}:0x{:04x}, {})",
                    g.index, g.name, g.vendor_id, g.device_id, g.kind
                );
            }
            Err(2)
        }
    }
}

fn apply(vm: &str, rest: &[String]) -> i32 {
    let mut ctl = std::env::var("REIMS_CTL").unwrap_or_else(|_| "reims-ctl".to_string());
    let mut dry_run = false;
    let mut cpu = default_cpu().to_string();
    let mut i = 0;
    while i < rest.len() {
        match rest[i].as_str() {
            "--dry-run" => dry_run = true,
            "--cpu" => {
                i += 1;
                match rest.get(i).map(String::as_str) {
                    Some("apple-m4") | Some("host") | Some("auto") => {
                        cpu = match rest[i].as_str() {
                            "auto" => default_cpu().to_string(),
                            other => other.to_string(),
                        };
                    }
                    _ => {
                        eprintln!("nvbridge apply: --cpu expects apple-m4, host or auto");
                        return 64;
                    }
                }
            }
            "--reims-ctl" => {
                i += 1;
                if let Some(p) = rest.get(i) {
                    ctl = p.clone();
                } else {
                    eprintln!("nvbridge apply: --reims-ctl needs a path");
                    return 64;
                }
            }
            other => {
                eprintln!("nvbridge apply: unknown argument {other:?}");
                return 64;
            }
        }
        i += 1;
    }
    let g = match find_nvidia() {
        Ok(g) => g,
        Err(code) => return code,
    };
    let args = reims_set_args(vm, &g, &cpu);
    let shown = format!(
        "{} {}",
        ctl,
        args.iter()
            .map(|a| format!("'{}'", a.replace('\'', "'\\''")))
            .collect::<Vec<_>>()
            .join(" ")
    );
    println!("# NVIDIA vGPU wiring for VM {vm:?}");
    println!("# GPU: [{}] {} ({})", g.index, g.name, g.driver);
    println!("{shown}");
    if dry_run {
        return 0;
    }
    let status = Command::new(&ctl).args(&args).status();
    match status {
        Ok(s) if s.success() => {
            println!("nvbridge: applied; start with `{} start {}`", ctl, vm);
            0
        }
        Ok(s) => {
            eprintln!("nvbridge: {ctl} exited with {s}");
            s.code().unwrap_or(1)
        }
        Err(e) => {
            eprintln!("nvbridge: could not run {ctl}: {e}");
            127
        }
    }
}

// ---------------------------------------------------------------------------
// CUDA driver API, loaded at runtime (no NVIDIA headers or link dependency).
// ---------------------------------------------------------------------------

type CUresult = i32;
type CUdevice = i32;

#[allow(dead_code)]
struct Cuda {
    lib: libloading::Library,
    cu_init: unsafe extern "C" fn(u32) -> CUresult,
    cu_device_get_count: unsafe extern "C" fn(*mut i32) -> CUresult,
    cu_device_get: unsafe extern "C" fn(*mut CUdevice, i32) -> CUresult,
    cu_device_get_name: unsafe extern "C" fn(*mut i8, CUdevice, i32) -> CUresult,
    cu_device_total_mem: unsafe extern "C" fn(*mut usize, CUdevice) -> CUresult,
    cu_device_get_attribute: unsafe extern "C" fn(*mut i32, i32, CUdevice) -> CUresult,
    cu_ctx_create: unsafe extern "C" fn(*mut *mut c_void, u32, CUdevice) -> CUresult,
    cu_ctx_destroy: unsafe extern "C" fn(*mut c_void) -> CUresult,
    cu_ctx_synchronize: unsafe extern "C" fn() -> CUresult,
    cu_module_load_data: unsafe extern "C" fn(*mut *mut c_void, *const c_void) -> CUresult,
    cu_module_unload: unsafe extern "C" fn(*mut c_void) -> CUresult,
    cu_module_get_function: unsafe extern "C" fn(*mut *mut c_void, *mut c_void, *const i8) -> CUresult,
    cu_mem_alloc: unsafe extern "C" fn(*mut u64, usize) -> CUresult,
    cu_mem_free: unsafe extern "C" fn(u64) -> CUresult,
    cu_launch_kernel: unsafe extern "C" fn(
        *mut c_void,
        u32, u32, u32,
        u32, u32, u32,
        u32,
        *mut c_void,
        *const *mut c_void,
        *const *mut c_void,
    ) -> CUresult,
}

#[derive(Debug)]
struct CudaDevice {
    name: String,
    major: i32,
    minor: i32,
    vram_bytes: usize,
}

macro_rules! sym {
    ($lib:expr, $name:literal, $ty:ty) => {{
        let s = unsafe { $lib.get::<$ty>(concat!($name, "\0").as_bytes()) }
            .map_err(|e| format!("missing CUDA symbol {}: {e}", $name))?;
        *s
    }};
}

impl Cuda {
    fn load() -> Result<Cuda, String> {
        #[cfg(target_os = "windows")]
        let names = ["nvcuda.dll"];
        #[cfg(target_os = "macos")]
        let names: [&str; 0] = [];
        #[cfg(all(unix, not(target_os = "macos")))]
        let names = ["libcuda.so.1", "libcuda.so"];

        let mut lib = None;
        for n in names {
            if let Ok(l) = unsafe { libloading::Library::new(n) } {
                lib = Some(l);
                break;
            }
        }
        let lib = lib.ok_or_else(|| "CUDA driver library not found".to_string())?;
        let cuda = Cuda {
            cu_init: sym!(lib, "cuInit", unsafe extern "C" fn(u32) -> CUresult),
            cu_device_get_count: sym!(lib, "cuDeviceGetCount", unsafe extern "C" fn(*mut i32) -> CUresult),
            cu_device_get: sym!(lib, "cuDeviceGet", unsafe extern "C" fn(*mut CUdevice, i32) -> CUresult),
            cu_device_get_name: sym!(lib, "cuDeviceGetName", unsafe extern "C" fn(*mut i8, CUdevice, i32) -> CUresult),
            cu_device_total_mem: sym!(lib, "cuDeviceTotalMem_v2", unsafe extern "C" fn(*mut usize, CUdevice) -> CUresult),
            cu_device_get_attribute: sym!(lib, "cuDeviceGetAttribute", unsafe extern "C" fn(*mut i32, i32, CUdevice) -> CUresult),
            cu_ctx_create: sym!(lib, "cuCtxCreate_v2", unsafe extern "C" fn(*mut *mut c_void, u32, CUdevice) -> CUresult),
            cu_ctx_destroy: sym!(lib, "cuCtxDestroy_v2", unsafe extern "C" fn(*mut c_void) -> CUresult),
            cu_ctx_synchronize: sym!(lib, "cuCtxSynchronize", unsafe extern "C" fn() -> CUresult),
            cu_module_load_data: sym!(lib, "cuModuleLoadData", unsafe extern "C" fn(*mut *mut c_void, *const c_void) -> CUresult),
            cu_module_unload: sym!(lib, "cuModuleUnload", unsafe extern "C" fn(*mut c_void) -> CUresult),
            cu_module_get_function: sym!(lib, "cuModuleGetFunction", unsafe extern "C" fn(*mut *mut c_void, *mut c_void, *const i8) -> CUresult),
            cu_mem_alloc: sym!(lib, "cuMemAlloc_v2", unsafe extern "C" fn(*mut u64, usize) -> CUresult),
            cu_mem_free: sym!(lib, "cuMemFree_v2", unsafe extern "C" fn(u64) -> CUresult),
            cu_launch_kernel: sym!(lib, "cuLaunchKernel", unsafe extern "C" fn(
                *mut c_void, u32, u32, u32, u32, u32, u32, u32, *mut c_void,
                *const *mut c_void, *const *mut c_void,
            ) -> CUresult),
            lib,
        };
        let rc = unsafe { (cuda.cu_init)(0) };
        if rc != 0 {
            return Err(format!("cuInit failed ({rc})"));
        }
        Ok(cuda)
    }

    fn count(&self) -> Result<i32, String> {
        let mut n = 0i32;
        let rc = unsafe { (self.cu_device_get_count)(&mut n) };
        if rc != 0 { Err(format!("cuDeviceGetCount failed ({rc})")) } else { Ok(n) }
    }

    fn device_info(&self, i: i32) -> Result<CudaDevice, String> {
        let mut dev: CUdevice = 0;
        let rc = unsafe { (self.cu_device_get)(&mut dev, i) };
        if rc != 0 { return Err(format!("cuDeviceGet failed ({rc})")); }
        let mut buf = [0i8; 256];
        let rc = unsafe { (self.cu_device_get_name)(buf.as_mut_ptr(), dev, 256) };
        if rc != 0 { return Err(format!("cuDeviceGetName failed ({rc})")); }
        let name = unsafe { CStr::from_ptr(buf.as_ptr()) }.to_string_lossy().to_string();
        let mut vram: usize = 0;
        let rc = unsafe { (self.cu_device_total_mem)(&mut vram, dev) };
        if rc != 0 { return Err(format!("cuDeviceTotalMem failed ({rc})")); }
        // CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MAJOR = 75, MINOR = 76.
        let mut major = 0i32;
        let mut minor = 0i32;
        unsafe {
            (self.cu_device_get_attribute)(&mut major, 75, dev);
            (self.cu_device_get_attribute)(&mut minor, 76, dev);
        }
        Ok(CudaDevice { name, major, minor, vram_bytes: vram })
    }
}

const CUDA_PTX: &str = r#"
.version 6.0
.target sm_50
.address_size 64

.visible .entry nvbridge_bench(.param .u64 out, .param .u32 iters)
{
    .reg .pred %p<2>;
    .reg .u32 %r<8>;
    .reg .u64 %rd<5>;
    ld.param.u64 %rd1, [out];
    ld.param.u32 %r1, [iters];
    mov.u32 %r2, %tid.x;
    mov.u32 %r3, %ntid.x;
    mov.u32 %r4, %ctaid.x;
    mad.lo.u32 %r5, %r4, %r3, %r2;
    mov.u32 %r0, 12345;
L_loop:
    mad.lo.u32 %r0, %r0, 1664525, 1013904223;
    xor.b32 %r6, %r0, %r5;
    add.u32 %r0, %r0, %r6;
    sub.u32 %r1, %r1, 1;
    setp.ne.u32 %p1, %r1, 0;
    @%p1 bra L_loop;
    mul.wide.u32 %rd2, %r5, 4;
    add.u64 %rd3, %rd1, %rd2;
    st.global.u32 [%rd3], %r0;
    ret;
}
"#;

fn cuda_bench(require: bool) -> i32 {
    let cuda = match Cuda::load() {
        Ok(c) => c,
        Err(e) => {
            println!("cuda_bench: unavailable ({e})");
            return if require { 3 } else { 0 };
        }
    };
    let n = match cuda.count() {
        Ok(n) if n > 0 => n,
        other => {
            println!("cuda_bench: unavailable ({other:?})");
            return if require { 3 } else { 0 };
        }
    };
    match cuda.device_info(0) {
        Ok(d) => println!(
            "cuda_bench: device0={:?} cc={}.{} vram_mib={} devices={}",
            d.name, d.major, d.minor, d.vram_bytes / (1024 * 1024), n
        ),
        Err(e) => {
            println!("cuda_bench: device query failed ({e})");
            return if require { 3 } else { 0 };
        }
    }
    let mut dev: CUdevice = 0;
    if unsafe { (cuda.cu_device_get)(&mut dev, 0) } != 0 {
        println!("cuda_bench: cuDeviceGet failed");
        return if require { 3 } else { 0 };
    }
    let mut ctx: *mut c_void = std::ptr::null_mut();
    let rc = unsafe { (cuda.cu_ctx_create)(&mut ctx, 0, dev) };
    if rc != 0 {
        println!("cuda_bench: cuCtxCreate failed ({rc})");
        return if require { 3 } else { 0 };
    }
    let ptx = CString::new(CUDA_PTX).unwrap();
    let mut module: *mut c_void = std::ptr::null_mut();
    let rc = unsafe { (cuda.cu_module_load_data)(&mut module, ptx.as_ptr() as *const c_void) };
    if rc != 0 {
        println!("cuda_bench: cuModuleLoadData (PTX JIT) failed ({rc})");
        unsafe { (cuda.cu_ctx_destroy)(ctx) };
        return if require { 3 } else { 0 };
    }
    let fname = CString::new("nvbridge_bench").unwrap();
    let mut func: *mut c_void = std::ptr::null_mut();
    let rc = unsafe { (cuda.cu_module_get_function)(&mut func, module, fname.as_ptr()) };
    if rc != 0 {
        println!("cuda_bench: cuModuleGetFunction failed ({rc})");
        unsafe {
            (cuda.cu_module_unload)(module);
            (cuda.cu_ctx_destroy)(ctx);
        }
        return if require { 3 } else { 0 };
    }

    const THREADS: u32 = 1 << 20; // 1,048,576 threads
    const ITERS: u32 = 20_000; // 6 integer ops per iteration => 125.8 Gops total
    const OPS_PER_ITER: u64 = 6;
    let bytes = (THREADS as usize) * 4;
    let mut out_dev: u64 = 0;
    let rc = unsafe { (cuda.cu_mem_alloc)(&mut out_dev, bytes) };
    if rc != 0 {
        println!("cuda_bench: cuMemAlloc({bytes}) failed ({rc})");
        unsafe {
            (cuda.cu_module_unload)(module);
            (cuda.cu_ctx_destroy)(ctx);
        }
        return if require { 3 } else { 0 };
    }

    let grid = THREADS.div_ceil(256);
    let launch = |iters: u32| -> i32 {
        let mut out_arg = out_dev;
        let mut it = iters;
        let p: [*mut c_void; 2] = [
            &mut out_arg as *mut u64 as *mut c_void,
            &mut it as *mut u32 as *mut c_void,
        ];
        unsafe {
            let rc = (cuda.cu_launch_kernel)(
                func, grid, 1, 1, 256, 1, 1, 0, std::ptr::null_mut(), p.as_ptr(), std::ptr::null(),
            );
            if rc != 0 { return rc; }
            (cuda.cu_ctx_synchronize)()
        }
    };
    // Warm-up and JIT compile.
    let rc = launch(ITERS / 10);
    if rc != 0 {
        println!("cuda_bench: warm-up launch failed ({rc})");
        unsafe {
            (cuda.cu_mem_free)(out_dev);
            (cuda.cu_module_unload)(module);
            (cuda.cu_ctx_destroy)(ctx);
        }
        return if require { 3 } else { 0 };
    }
    let mut best_ms = f64::MAX;
    for _ in 0..5 {
        let t = Instant::now();
        let rc = launch(ITERS);
        let ms = t.elapsed().as_secs_f64() * 1000.0;
        if rc != 0 {
            println!("cuda_bench: launch failed ({rc})");
            break;
        }
        best_ms = best_ms.min(ms);
    }
    let total_ops = THREADS as u64 * ITERS as u64 * OPS_PER_ITER;
    if best_ms < f64::MAX {
        let gops = total_ops as f64 / (best_ms * 1e6);
        println!(
            "cuda_bench: threads={THREADS} iters={ITERS} ops={total_ops} best_ms={best_ms:.3} throughput_gops={gops:.1}"
        );
    }
    unsafe {
        (cuda.cu_mem_free)(out_dev);
        (cuda.cu_module_unload)(module);
        (cuda.cu_ctx_destroy)(ctx);
    }
    if best_ms == f64::MAX && require { 3 } else { 0 }
}

fn usage() -> ! {
    eprintln!(
        "nvbridge {VERSION} — NVIDIA Vulkan/CUDA bridge for Reims vGPU\n\
         usage:\n  \
           nvbridge probe                 enumerate Vulkan/CUDA and pick the NVIDIA GPU\n  \
           nvbridge plan [VM_NAME]        print env + reims-ctl set command for a VM\n  \
           nvbridge apply VM [--reims-ctl PATH] [--cpu auto|apple-m4|host] [--dry-run]  run that reims-ctl set now\n  \
           nvbridge cuda-bench [--require] run CUDA PTX microbenchmark (default exit 0 if no GPU)\n  \
           nvbridge version"
    );
    std::process::exit(64)
}

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let code = match args.first().map(String::as_str) {
        Some("probe") => print_probe(),
        Some("plan") => print_plan(args.get(1).map(String::as_str).unwrap_or("macos")),
        Some("apply") => match args.get(1) {
            Some(vm) => apply(vm, &args[2..]),
            None => {
                eprintln!("nvbridge apply: VM name is required");
                64
            }
        },
        Some("cuda-bench") => cuda_bench(args.iter().any(|a| a == "--require")),
        Some("version") | Some("--version") | Some("-V") => {
            println!("nvbridge {VERSION}");
            0
        }
        _ => usage(),
    };
    std::process::exit(code);
}
#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn driver_names_follow_vulkan_spec() {
        assert_eq!(driver_name(vk::DriverId::NVIDIA_PROPRIETARY.as_raw() as u32), "NVIDIA");
        assert_eq!(driver_name(vk::DriverId::MESA_LLVMPIPE.as_raw() as u32), "Mesa lavapipe");
        assert_eq!(driver_name(vk::DriverId::MESA_RADV.as_raw() as u32), "Mesa RADV");
        assert_eq!(driver_name(vk::DriverId::AMD_PROPRIETARY.as_raw() as u32), "AMD proprietary");
    }

    #[test]
    fn icd_separator_is_platform_specific() {
        if cfg!(windows) {
            assert_eq!(icd_list_separator(), ';');
        } else {
            assert_eq!(icd_list_separator(), ':');
        }
    }
}
