# apple-vm-runner

在 GitHub Runner 和 Linux 主机上搭建 **Apple M4（QEMU TCG）+ Apple GPU 半虚拟化 + NVIDIA 显卡加速 + Stela 虚拟机专用 UEFI** 的一套可复现工程。

> 结论先行（所有数字以本仓库 GitHub Actions 的实测 artifact 为准）：
> - `apple-m4` CPU 模型已打进 Reims 的 QEMU fork，可在 x86-64 Linux/Windows 的 TCG 上真正执行 ARM64 代码并跑通校验与基准。
> - **x86-64 宿主上的纯 TCG 达不到全项原生 50%**：本轮优化后，表现最好的官方 run [52333930474](https://github.com/2cn79nfpnb-png/apple-vm-runner/actions/runs/52333930474)（Xeon 6975P 宿主）为几何平均 **28.31%**、算术平均 **34.30%**，其中延迟受限的 `alu_chain` 为 **55.71%**（超过 50%）；慢一档宿主上的两次重复实测（run 52517702747 / 52519695736）为几何平均 19.73–21.16%、算术平均 24.36–26.29%（GitHub 托管 x86 Runner 的 CPU 型号/负载不同，QEMU 耗时相差可达 1.3–2.8 倍）。`alu_ilp`、`fp` 等峰值吞吐基准受“每条 guest 指令需要多条 host 指令 + softmmu 边界”限制，纯 TCG 在架构上无法全项 ≥50%；不伪造成“达标”。要稳定 ≥50% 必须让 VM 跑在 Apple Silicon（HVF）或 arm64 KVM 的硬件虚拟化上（`nvbridge` 在 arm64 自动改用 `-cpu host`）。逐项见 [docs/performance-results.md](docs/performance-results.md)。
> - 本轮实际落地的 TCG 优化：`0002` 为 round-to-nearest-even 下有限正规 double 加法加入宿主 FPU 快速路径（TwoSum 判定精确性，仅有不精确时置 `float_flag_inexact`，其余回退 softfloat）；`0003` 在优化器内做有界的 global 延迟写回/转发；构建关闭 QEMU 11 默认的 `-fzero-call-used-regs=used-gpr` / stack-protector 等热路径 hardening 开销。PGO、LTO、no-PIE、Clang、放宽 pending 上限都用同机 A/B（`perf-ab` workflow）测过，未采用（中性或更慢），详见性能文档。
> - Apple GPU 走 Reims 的**半虚拟化 GPU**（`reims-graphics-pci`，宿主机 Vulkan 后端；`nvbridge` 负责锁定 NVIDIA 独立显卡、CUDA 自检，并写入 VM 配置）；不是直通，也不是在 TCG 里逐条模拟 Apple GPU 指令。
> - Stela 的 VM-only UEFI 通过 `vm` feature 移除了物理 GPU 栈（nouveau/NVK/amdgpu 从默认构建剥离，`gpu::stack::start_kernel` 不再编入），并在运行时拒绝裸机安装/主机检查/存储检查选项（这些路径的代码本身仍在镜像中，未做逐函数的编译期裁剪），采用标准 `\EFI\BOOT\BOOTX64.EFI` 布局，并在 OVMF 下用自带的 ARM64 测试内核验证。

## 仓库结构

| 路径 | 作用 |
|---|---|
| `patches/qemu/0001-target-arm-tcg-add-apple-m-series-cpu-models.patch` | 给 Reims QEMU fork 增加 `apple-m1`…`apple-m4` CPU 模型（M4 P 核 `0x611f0530` / E 核 `0x611f0520`） |
| `patches/qemu/0002-tcg-fp64-exact-fastpath.patch` | 有限正规 double 加法宿主 FPU 快速路径（精确/不精确均走宿主，其余回退 softfloat） |
| `patches/qemu/0003-tcg-optimize-bounded-global-forwarding.patch` | TCG 优化器内有界全局变量延迟写回/转发（减少 EBB 内 env 读写） |
| `.github/workflows/m4-reims.yml` | 在 `ubuntu-24.04` 构建打过补丁的 QEMU（`-O3 -march=native`，关闭热路径 hardening），校验 `-cpu help`、跑 `verify.elf`，并用同一份 ARM64 基准对比 `ubuntu-24.04-arm` 原生 Runner 的百分比 |
| `.github/workflows/perf-ab.yml` | 手动同机 A/B：下载两个已有 QEMU artifact 交替跑基准，排除 GitHub 宿主 CPU 波动（PGO/LTO/no-PIE/FP 改动均用它验证） |
| `.github/workflows/runner-native-metal.yml` | 在 `macos-15`（Apple M1 Virtual，Apple Paravirtual Metal）上跑 Metal AArch64 预解码器基准与原生 CPU 基准 |
| `gpu-tcg/` | Metal 预解码器原型（100 万条指令 0 差异；批量吞吐约为 CPU 解释的 7.7×） |
| `nvbridge/` | Rust 编写：枚举 Vulkan 设备、优先选 discrete NVIDIA、探测 CUDA、执行 CUDA PTX 基准；`probe` / `plan` / `apply` / `cuda-bench`。NVDEC/NVENC 视频路径由 Reims 自身提供，nvbridge 不探测 |
| `.github/workflows/nvbridge.yml` | 在 Ubuntu/Windows Runner 构建并做无 GPU 降级自测 |
| `stela-vm-uefi/patches/0001-stela-vm-only-uefi.patch` | 给 Stambha 的 `stela-boot` 增加 `vm` feature，把 `nouveau-port` 拆成可选 `nouveau`，VM 模式拒绝裸机安装/检查选项并跳过裸机复位原因读取 |
| `.github/workflows/stela-vm-uefi.yml` | 构建 `stela-vm.efi`，打包标准 UEFI FAT 镜像，OVMF 下用 `--system` 测试内核启动验证（run 52292711654 通过，`scenario.passed=true`） |
| `scripts/install-reims-macos.sh` | 自动安装/配置/启动：拉取 Reims nightly、创建 arm64 macOS VM、调用 `nvbridge apply` 写 NVIDIA + `-cpu apple-m4`、计时（本地 IPSW 时排除下载），检查 ≤20 分钟 |
| `bench/` | 固定工作量的 ARM64 机器码基准（`suite.S`、`native_bench.c`） |

> **关于 Stela UEFI 与 macOS 的关系**：两者不在同一条启动链上。macOS arm64 由 Reims QEMU 的 `vmapple` 机器模拟 Apple 固件（IPSW 内的 iBoot/LLB 等）启动，**不使用 Stela**；Stela 是独立的 x86_64 UEFI 引导器（Stambha/Stela OS 及测试内核），无法引导 arm64 macOS。把 Stela 改成“只引导 macOS”在架构上不成立；删除 Stela 不影响 macOS VM。
>
> **加速结论（2026-12-29 补充实测）**：GitHub 的 `ubuntu-24.04-arm` Runner 没有 `/dev/kvm`，同 ISA ARM64 TCG 几何平均仅 19.83%（算术 24.32%），不比 x86 最快 28.31%/34.30% 更快；`macos-26-arm64` Runner 的 `kern.hv_support=0`（无嵌套 HVF）。因此 GitHub 托管 Runner 没有可用的硬件加速，稳定 ≥50% 需要外部 ARM64 KVM 主机或 Apple Silicon Mac 的 HVF。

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

1. **性能 50%**：`benchmark-percent` job 会自动计算 `QEMU apple-m4 on x86-64 TCG / 原生 arm64 Runner` 的逐项百分比并写进 job summary。纯 TCG 在 x86 上不可能全项 ≥50%：依赖链/分支等延迟受限项可以超过 50%（`alu_chain` 实测 55.71%），但 `alu_ilp`/`fp` 等峰值吞吐项上限明显更低；且百分比随 x86 Runner 宿主 CPU 波动（同一份代码 21–28% 几何平均）。要稳定达标的硬件路径是 Apple Silicon HVF 或 arm64 KVM，本仓库的 QEMU 补丁和脚本在两种环境都可用。另：`m4-reims-qemu` artifact 用 `-march=native` 构建，只能在同代/更新的 x86-64 CPU 上直接运行；分发到其他机器请按目标 CPU 重新构建（如 `-march=x86-64-v3`）。
2. **Apple GPU**：Reims 的 Metal 设备由宿主 Vulkan GPU 提供（`reims-graphics-pci`），guest 内由 Reims 自动注入的 kext 驱动。`gpu-tcg` 是纯模拟方向的实验（AArch64 GPU 预解码器），尚未接入 TCG 热路径。
3. **NVIDIA 驱动栈**：`nvbridge` 不链接 NVIDIA 专有库，在无 NVIDIA 显卡的 Runner 上正常降级；真实 RTX 5080/5070 上会选 discrete NVIDIA、设置 `MESA_VK_DEVICE_SELECT` / `VK_LOADER_DEVICE_SELECT` / `VK_DRIVER_FILES`，并通过 `libcuda` 的 PTX JIT 做算力自检。Reims 的 `nvidia.rs` 已带 NVDEC/NVENC/CUDA 视频零拷贝路径。
4. **Stela VM UEFI**：已在 run 52292711654 构建并通过 OVMF 启动测试（串口含 `STELA VM-ONLY UEFI` 与测试内核 `STELA OK`，见 `dist/stela-vm-boot-serial.log` / Release 资产）。VM 镜像不携带物理 GPU 驱动栈，因此不会在裸机绑定 nouveau/amdgpu；ARM 客户机的显示/GPU 由 Reims vGPU 提供。裸机 Stela 仍可用默认 feature（`nouveau`）构建。
5. 许可证：QEMU 补丁与 Stela 补丁沿用上游；`nvbridge` 为 GPL-2.0-or-later；`gpu-tcg` 见其 `COPYING`。
