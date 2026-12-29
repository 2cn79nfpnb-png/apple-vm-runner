# 架构

```
┌──────────────────────── macOS arm64 guest ────────────────────────┐
│  Metal apps ──► Reims guest kexts ──► virtio/reims-graphics-pci    │
│  macOS kernel / apps on Apple M4 model (P-core 0x611f0530)         │
└───────────────────────────────┬───────────────────────────────────┘
                                │ QEMU vmapple (Reims fork)
┌───────────────────────────────▼───────────────────────────────────┐
│ QEMU TCG/HVF/KVM                                                  │
│  • apple-m1..apple-m4 CPU models (0001 patch)                     │
│  • Reims vGPU host library ──► Vulkan ──► NVIDIA RTX (nvbridge)   │
│  • NVDEC/NVENC/CUDA video paths (Reims nvidia.rs)                 │
└───────────────────────────────┬───────────────────────────────────┘
                                │
   Stela VM-only UEFI (x86_64) ─┘（独立组件，**不参与 macOS arm64 启动**：
   仅引导 Stela/Stambha 的 x86_64 系统与测试内核；macOS 由 vmapple/Apple 固件引导）
```

## nvbridge

- `probe`：用 `ash` 枚举 Vulkan 物理设备，输出 vendor/device/type/VRAM/驱动；优先 discrete 0x10de。
- `plan VM`：打印 `reims-ctl set VM --gpu <name> --extra-args '-cpu apple-m4'` 与三个环境变量。
- `apply VM`：真正执行上面的 `reims-ctl set`，把 NVIDIA GPU 与 M4 CPU 写进 VM 配置；无 NVIDIA 时返回 2 且不破坏配置。
- `cuda-bench`：通过 `libloading` 加载 `libcuda`，内嵌 PTX 用驱动 JIT 执行整数微基准；无 CUDA 时优雅输出 `unavailable`。
- 不链接任何 NVIDIA 专有库，因此在 CI 和普通无 GPU 电脑上都能构建/自测。

## Stela VM-only UEFI

对 `garvitsurana271/stambha`（commit `cbd87be`）做最小补丁：

1. `stela-boot` 的 `stela-drivers` 依赖去掉硬编码 `nouveau-port`；新增 feature：
   - `default = ["nouveau"]` 保持裸机镜像行为不变；
   - `nouveau = ["stela-drivers/nouveau-port"]`；
   - `vm = []`，配合 `--no-default-features --features vm` 得到无物理 GPU 栈的镜像。
2. `main.rs`：VM 构建打印 `STELA VM-ONLY UEFI` 标记，不读裸机复位原因寄存器；在读到 `stela.cfg` 后强制拒绝非 `--system` 选项（裸机 installer / host-check / storage-check 路径不再可用）。
3. CI 将结果放到 `\EFI\BOOT\BOOTX64.EFI`（标准可移动介质路径）并生成 64 MiB FAT32 镜像 `stela-vm-uefi.img`。
4. OVMF 冒烟：`cargo xtask boot run --image stela-vm.efi` 在 QEMU x86 的 OVMF 里加载 Stela，再运行 Stela 自带的 ARM64 test kernel，校验串口日志。
