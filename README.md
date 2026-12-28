# apple-vm-runner

在 GitHub Runner 和 Linux 主机上搭建 **Apple M4（QEMU TCG）+ Apple GPU 半虚拟化 + NVIDIA 显卡加速 + Stela 虚拟机专用 UEFI** 的一套可复现工程。

> 结论先行（所有数字以本仓库 GitHub Actions 的实测 artifact 为准）：
> - `apple-m4` CPU 模型已打进 Reims 的 QEMU fork，可在 x86-64 Linux/Windows 的 TCG 上真正执行 ARM64 代码并跑通校验与基准。
> - **x86-64 宿主上的纯 TCG 达不到原生 50%**：实测几何平均 13.64%（最新 run 52290404738；前一次 run 52287436848 为 24.68%，宿主性能波动约 2.8 倍），逐项见 [docs/performance-results.md](docs/performance-results.md)。不伪造成“达标”；要 ≥50% 必须让 VM 跑在 Apple Silicon（HVF）或 arm64 KVM 的硬件虚拟化上（`nvbridge` 在 arm64 自动改用 `-cpu host`）。
> - Apple GPU 走 Reims 的**半虚拟化 GPU**（`reims-graphics-pci`，宿主机 Vulkan 后端；`nvbridge` 负责锁定 NVIDIA 独立显卡、CUDA 自检，并写入 VM 配置）；不是直通，也不是在 TCG 里逐条模拟 Apple GPU 指令。
> - Stela 的 VM-only UEFI 去掉了物理 GPU 栈（nouveau/NVK/amdgpu 从默认构建剥离）和裸机安装/主机检查/存储检查路径，采用标准 `\EFI\BOOT\BOOTX64.EFI` 布局，并在 OVMF 下用自带的 ARM64 测试内核验证。

## 仓库结构

| 路径 | 作用 |
|---|---|
| `patches/qemu/0001-target-arm-tcg-add-apple-m-series-cpu-models.patch` | 给 Reims QEMU fork 增加 `apple-m1`…`apple-m4` CPU 模型（M4 P 核 `0x611f0530` / E 核 `0x611f0520`） |
| `.github/workflows/m4-reims.yml` | 在 `ubuntu-24.04` 构建打过补丁的 QEMU，校验 `-cpu help`、跑 `verify.elf`，并用同一份 ARM64 基准对比 `ubuntu-24.04-arm` 原生 Runner 的百分比 |
| `.github/workflows/runner-native-metal.yml` | 在 `macos-15`（Apple M1 Virtual，Apple Paravirtual Metal）上跑 Metal AArch64 预解码器基准与原生 CPU 基准 |
| `gpu-tcg/` | Metal 预解码器原型（100 万条指令 0 差异；批量吞吐约为 CPU 解释的 7.7×） |
| `nvbridge/` | Rust 编写：枚举 Vulkan 设备、优先选 discrete NVIDIA、探测 CUDA、执行 CUDA PTX 基准；`probe` / `plan` / `apply` / `cuda-bench`。NVDEC/NVENC 视频路径由 Reims 自身提供，nvbridge 不探测 |
| `.github/workflows/nvbridge.yml` | 在 Ubuntu/Windows Runner 构建并做无 GPU 降级自测 |
| `stela-vm-uefi/patches/0001-stela-vm-only-uefi.patch` | 给 Stambha 的 `stela-boot` 增加 `vm` feature，把 `nouveau-port` 拆成可选 `nouveau`，VM 模式拒绝裸机安装/检查选项并跳过裸机复位原因读取 |
| `.github/workflows/stela-vm-uefi.yml` | 构建 `stela-vm.efi`，打包标准 UEFI FAT 镜像，OVMF 下用 `--system` 测试内核启动验证（run 52292711654 通过，`scenario.passed=true`） |
| `scripts/install-reims-macos.sh` | 自动安装/配置/启动：拉取 Reims nightly、创建 arm64 macOS VM、调用 `nvbridge apply` 写 NVIDIA + `-cpu apple-m4`、计时（本地 IPSW 时排除下载），检查 ≤20 分钟 |
| `bench/` | 固定工作量的 ARM64 机器码基准（`suite.S`、`native_bench.c`） |

## 快速开始

```bash
# 1) 在支持的 Linux 主机（推荐 arm64 + KVM；x86-64 走 TCG 会慢）
./scripts/install-reims-macos.sh --ipsw /path/to/UniversalMac.ipsw --vm macos-m4 --headless

# 2) 已有 Reims：只把 GPU 与 CPU 配置接到 VM 上
#    Release 资产名带架构/glibc 后缀；glibc < 2.39（如 Ubuntu 22.04）用 -glibc235 版。
NVB="${NVB:-./dist/nvbridge-linux-x86_64-glibc235}"   # 24.04+ 可用 nvbridge-linux-x86_64
"$NVB" probe
"$NVB" apply macos-m4
"$NVB" cuda-bench

# 3) 看计划执行的设置（不实际改 VM）
"$NVB" plan macos-m4
```

详细说明见 [docs/performance.md](docs/performance.md)、[docs/performance-results.md](docs/performance-results.md)、[docs/architecture.md](docs/architecture.md)、[docs/install.md](docs/install.md)。

## 状态与边界（诚实声明）

1. **性能 50%**：`benchmark-percent` job 会自动计算 `QEMU apple-m4 on x86-64 TCG / 原生 arm64 Runner` 的逐项百分比并写进 job summary。纯 TCG 在 x86 上不可能整体超过 50%（整数依赖链历史上 50–58%，FP/memcpy 明显更低）；要达标的硬件路径是 Apple Silicon HVF 或 arm64 KVM，本仓库的 QEMU 补丁和脚本在两种环境都可用。
2. **Apple GPU**：Reims 的 Metal 设备由宿主 Vulkan GPU 提供（`reims-graphics-pci`），guest 内由 Reims 自动注入的 kext 驱动。`gpu-tcg` 是纯模拟方向的实验（AArch64 GPU 预解码器），尚未接入 TCG 热路径。
3. **NVIDIA 驱动栈**：`nvbridge` 不链接 NVIDIA 专有库，在无 NVIDIA 显卡的 Runner 上正常降级；真实 RTX 5080/5070 上会选 discrete NVIDIA、设置 `MESA_VK_DEVICE_SELECT` / `VK_LOADER_DEVICE_SELECT` / `VK_DRIVER_FILES`，并通过 `libcuda` 的 PTX JIT 做算力自检。Reims 的 `nvidia.rs` 已带 NVDEC/NVENC/CUDA 视频零拷贝路径。
4. **Stela VM UEFI**：已在 run 52292711654 构建并通过 OVMF 启动测试（串口含 `STELA VM-ONLY UEFI` 与测试内核 `STELA OK`，见 `dist/stela-vm-boot-serial.log` / Release 资产）。VM 镜像不携带物理 GPU 驱动栈，因此不会在裸机绑定 nouveau/amdgpu；ARM 客户机的显示/GPU 由 Reims vGPU 提供。裸机 Stela 仍可用默认 feature（`nouveau`）构建。
5. 许可证：QEMU 补丁与 Stela 补丁沿用上游；`nvbridge` 为 GPL-2.0-or-later；`gpu-tcg` 见其 `COPYING`。
