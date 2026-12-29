# 架构

主线只负责 **arm64 macOS 虚拟机**；Stela 是无关的可选 extras，不在 macOS 启动链上。

```
┌──────────────────────── macOS arm64 guest ────────────────────────┐
│  Metal apps ──► Reims guest kexts ──► virtio/reims-graphics-pci    │
│  macOS kernel / apps on Apple M4 model (P-core 0x611f0530)         │
│  boot chain: IPSW iBoot/LLB/AUX (Apple firmware, vmapple machine)  │
└───────────────────────────────┬───────────────────────────────────┘
                                │ QEMU vmapple (Reims fork)
┌───────────────────────────────▼───────────────────────────────────┐
│ QEMU: TCG (x86-64 / fallback) 或 KVM/HVF (arm64 硬件虚拟化)       │
│  • apple-m1..apple-m4 CPU models (0001 patch)                     │
│  • Reims vGPU host library ──► Vulkan ──► NVIDIA RTX (nvbridge)   │
│  • NVDEC/NVENC/CUDA video paths (Reims nvidia.rs)                 │
└───────────────────────────────────────────────────────────────────┘
```

macOS arm64 **不使用通用的 x86_64 UEFI 固件**，也不使用 Stela：Reims 的 `vmapple` 机器模拟 Apple 固件，从 IPSW 里的 iBoot/LLB 等启动 macOS 内核。

## 加速分层

- **hardware tier**：arm64 Linux 且 `/dev/kvm` 可读写（`-cpu host`，KVM），或 Apple Silicon macOS 且 `kern.hv_support=1`（HVF）。这是稳定达到原生 ≥50% 的路径。
- **tcg tier**：x86-64 Linux/Windows，或无 KVM 的 arm64 主机，使用 `-cpu apple-m4`（TCG）。实测微基准几何平均 20–28%，只作兼容/开发用。
- `scripts/host-accel-check.sh` 自动报告 `accel_tier`，安装脚本据此选 `-cpu host` 或 `-cpu apple-m4`，`--require-hw-accel` 可在没有硬件虚拟化时直接拒绝运行。

## nvbridge

- `probe`：用 `ash` 枚举 Vulkan 物理设备，输出 vendor/device/type/VRAM/驱动；优先 discrete 0x10de。
- `plan VM`：打印 `reims-ctl set VM --gpu <name> --extra-args '-cpu host|apple-m4'` 与三个环境变量。
- `apply VM`：真正执行上面的 `reims-ctl set`，把 NVIDIA GPU 与 CPU 模型写进 VM 配置；无 NVIDIA 时返回 2 且不破坏配置。
- `cuda-bench`：通过 `libloading` 加载 `libcuda`，内嵌 PTX 用驱动 JIT 执行整数微基准；无 CUDA 时优雅输出 `unavailable`。
- 不链接任何 NVIDIA 专有库，因此在 CI 和普通无 GPU 电脑上都能构建/自测。

## 可选组件：Stela VM-only UEFI（`extras/stela-vm-uefi`）

Stela 是 x86_64 UEFI 引导器（Stambha/Stela OS 及测试内核），**不是 macOS 的 bootloader**，v0.3 起移到 `extras/stela-vm-uefi/`，不再进入默认 Release。其补丁、构建工作流 `stela-vm-uefi-optional.yml` 仍保留，供独立实验使用。
