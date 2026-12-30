# apple-vm-runner

在 Linux 主机和 GitHub Runner 上搭建 **Apple M4 macOS 虚拟机**（QEMU TCG 兼容模式 / arm64 KVM 或 Apple Silicon HVF 硬件加速）+ **Reims 半虚拟化 GPU** + **NVIDIA 显卡桥接** 的一套可复现工程。

> 结论先行（数字以 GitHub Actions 实测 artifact 为准）：
> - `apple-m4` CPU 模型已打进 Reims 的 QEMU fork；v0.3 起默认 QEMU 产物用 `-march=x86-64-v3` 构建（无 AVX-512 绑定，仅保留运行时 CPUID 分发的 `avx512` 符号）。实测 run [52533242450](https://github.com/2cn79nfpnb-png/apple-vm-runner/actions/runs/52533242450) 为几何平均 **23.42%**、算术平均 **29.01%**（`alu_chain` 46.82%）；历史 `-march=native` 最快宿主 run [52333930474](https://github.com/2cn79nfpnb-png/apple-vm-runner/actions/runs/52333930474) 为 **28.31% / 34.30%**（`alu_chain` 55.71%）。**x86-64 纯 TCG 在架构上无法全项 ≥50%**；要稳定 ≥50% 需要 ARM64 KVM 或 Apple Silicon HVF。实测 GitHub `ubuntu-24.04-arm` 没有 `/dev/kvm`（同 ISA TCG 几何平均 19.83%），`macos-26-arm64` 的 `kern.hv_support=0`（无嵌套 HVF），因此托管 Runner 没有可用的硬件加速。
> - 本轮 TCG 优化：`0002` 有限正规 double 加法宿主 FPU 快速路径（TwoSum 判精确性，不精确时置 `float_flag_inexact`，其余回退 softfloat）；`0003` 优化器内有界 global 延迟写回/转发；构建关闭热路径 hardening。PGO/LTO/no-PIE/Clang/放宽 pending 上限都用同机 A/B（`perf-ab`）测过，未采用。
> - Apple GPU 走 Reims 的**半虚拟化 GPU**（`reims-graphics-pci`，宿主机 Vulkan 后端；`nvbridge` 锁定 NVIDIA 独立显卡、CUDA 自检并写入 VM 配置）；不是直通，也不是在 TCG 里逐条模拟 Apple GPU 指令。
> - **Stela 不是 macOS 的 bootloader**：macOS arm64 由 Reims QEMU 的 `vmapple` 机器模拟 Apple 固件（IPSW 里的 iBoot/LLB 等）启动。v0.3 起 Stela VM-only UEFI 移到 `extras/stela-vm-uefi/` 可选实验，不再进入默认 Release。

## 仓库结构

| 路径 | 作用 |
|---|---|
| `patches/qemu/0001-target-arm-tcg-add-apple-m-series-cpu-models.patch` | 给 Reims QEMU fork 增加 `apple-m1`…`apple-m4` CPU 模型（M4 P 核 `0x611f0530` / E 核 `0x611f0520`） |
| `patches/qemu/0002-tcg-fp64-exact-fastpath.patch` | 有限正规 double 加法宿主 FPU 快速路径（精确/不精确均走宿主，其余回退 softfloat） |
| `patches/qemu/0003-tcg-optimize-bounded-global-forwarding.patch` | TCG 优化器内有界全局变量延迟写回/转发（减少 EBB 内 env 读写） |
| `.github/workflows/m4-reims.yml` | 在 `ubuntu-24.04` 构建打过补丁的 QEMU（`-O3 -march=x86-64-v3`，关闭热路径 hardening），校验无未分发的 AVX-512 zmm、`-cpu help`、`verify.elf`，并对比 `ubuntu-24.04-arm` 原生 Runner |
| `.github/workflows/perf-ab.yml` | 手动同机 A/B：下载两个已有 QEMU artifact 交替跑基准，排除 GitHub 宿主 CPU 波动 |
| `.github/workflows/installer-dryrun.yml` | mock `reims-ctl` 端到端测试安装脚本（IPSW 校验、白/黑截图判定、serial、计时、硬件加速拒绝） |
| `.github/workflows/nvbridge.yml` | Ubuntu/Windows 构建 nvbridge 并跑单元测试与无 GPU 降级自测 |
| `.github/workflows/runner-native-metal.yml` | `macos-15`（Apple M1 Virtual，Apple Paravirtual Metal）上跑 Metal 预解码器基准与原生 CPU 基准 |
| `gpu-tcg/` | Metal 预解码器原型（100 万条指令 0 差异；批量吞吐约 CPU 解释 7.7×） |
| `nvbridge/` | Rust：枚举 Vulkan 设备、优先 discrete NVIDIA、探测 CUDA、PTX 基准；`probe` / `plan` / `apply` / `cuda-bench` |
| `scripts/install-reims-macos.sh` | 自动安装/配置/启动：IPSW 校验、按 `host-accel-check.sh` 选 `host`/`apple-m4`、nvbridge apply、等待非黑截图、抓 serial、20 分钟计时报告 |
| `scripts/host-accel-check.sh` | 检测 ARM64 KVM / Apple HVF / TCG 分层；`--require-hw` 可在无硬件虚拟化时拒绝运行 |
| `scripts/check-screenshot.py` | 纯 stdlib PNG 解码，拒绝纯黑/损坏截图并输出非黑像素比例 |
| `scripts/test-install-dryrun.sh` | 7 阶段 mock 安装测试（本地/CI 已通过） |
| `extras/stela-vm-uefi/` | 可选 Stela x86_64 UEFI 实验（不参与 macOS 启动）；工作流 `stela-vm-uefi-optional.yml` |
| `packager/` | `macapp-pack`：把 macOS `.app`/`.dmg` 打成 Windows/Linux 单文件自解压启动器，经 Reims `reims-ctl` 送进运行中的 arm64 macOS VM；见 [packager/README.md](packager/README.md) |
| `.github/workflows/macapp-packager.yml` | Windows 原生 / Linux x86-64 / Linux Wine 跑 Windows PE / macOS arm64 四 job 验证打包器 |
| `bench/` | 固定工作量 ARM64 机器码基准（`suite.S`、`native_bench.c`） |
| `CHANGELOG.md` | 版本变更记录 |

## 快速开始

```bash
# 0) 先看宿主加速层级（hardware / tcg）
./scripts/host-accel-check.sh
./scripts/host-accel-check.sh --require-hw   # 只允许 ARM64 KVM / HVF

# 1) 在支持的 Linux 主机（推荐 arm64 + KVM；x86-64 走 TCG 会慢）
./scripts/install-reims-macos.sh \
  --ipsw /path/to/UniversalMac.ipsw --vm macos-m4 --headless --recreate --enforce-20min

# 2) 已有 Reims：只把 GPU 与 CPU 配置接到 VM 上
NVB="${NVB:-./dist/nvbridge-linux-x86_64-glibc235}"   # glibc < 2.39 用 -glibc235 版；24.04+ 可用 nvbridge-linux-x86_64
"$NVB" probe
"$NVB" apply macos-m4
"$NVB" cuda-bench
"$NVB" plan macos-m4

# 3) 可选：安装脚本 dry-run（无需真实 VM/GPU）
bash scripts/test-install-dryrun.sh
```

详细说明见 [CHANGELOG.md](CHANGELOG.md)、[docs/performance.md](docs/performance.md)、[docs/performance-results.md](docs/performance-results.md)、[docs/architecture.md](docs/architecture.md)、[docs/install.md](docs/install.md)、[packager/README.md](packager/README.md)。

## Windows / Linux 应用打包器（macapp-pack）

把 macOS `.app`/`.dmg` 与自解压启动器合成一个 `.exe`（或 Linux ELF）：静态分析 Mach-O、架构切片、私有框架/Metal 符号；真实运行时利用 Reims `reims-ctl` 创建 arm64 Apple Silicon macOS VM 并发送到运行中的只读 `Files` 光盘。详见 [packager/README.md](packager/README.md)。 **主控宿主锁定 x86-64 Windows / Linux，客体是 arm64 Apple Silicon macOS**：在 x86 上以 QEMU TCG 模拟 ARM 芯片的 macOS，不需要在 ARM 芯片上再套模拟器；Apple Silicon 真机原生跑 macOS，传统 x86 “黑苹果”是另一条路线。

- 启动器 0.3.0 自动完成 `list --json` → 缺 VM 时 `create` → 后台 `start` → 轮询等待运行中且 arm64 首次启动完成（`isc.pre-eacs`/`aux.pre-eacs` 两个普通文件消失；Windows 上处理 `aux.pre-eacs` 保留设备名）→ `send`，支持 `--no-start` / `--timeout` / `--poll` / `--ipsw`、`MACAPP_IPSW`、`MACAPP_CACHE_DIR`。完整 CLI 与流程见 [packager/README.md](packager/README.md)。 支持用 `--ipsw` 或 `MACAPP_IPSW` 指定本地 IPSW 路径（也可在 `pack` 时用 `--ipsw PATH` 固化进包；不拷贝/嵌入 IPSW 文件，仅引用路径）。
- CI 工作流四个 job：Linux 静态 ELF、Windows 原生（MSYS2 UCRT64）、Linux Wine 运行 Windows PE、macOS arm64 原生（`osacompile` 真 `.app` → 打包 → Install `.command`）。Linux / Windows / Wine 三个 job 都用 `packager/tests/mock_reims.c` 跑完整 mock 自动启动流程并验证 `payload delivered`；最新 run 与日志见 GitHub Actions。
- 诚实边界：Windows 版使用上游 Reims 预编译 QEMU（不含本仓库 `apple-m4` 命名 CPU 模型，走 `vmapple` TCG）；GitHub Runner 无 GPU/Vulkan/KVM/WHPX，`doctor` 在 Windows 报 `FAIL vulkan`、在 Linux 报内核/kvm/udmabuf/vulkan 失败（退出码均为 1），未在 CI 上真实启动 macOS 桌面；mock 全流程通过不等于真实 Reims VM 已启动或 `.app` 已在 macOS 客体内运行。真实使用仍需完成一次 Setup Assistant，在 macOS 内打开 `/Volumes/Files` 解压并双击 `Install <name>.command`（或打开 `.dmg`）。

## 状态与边界（诚实声明）

1. **性能 50%**：纯 TCG 在 x86-64 上无法全项 ≥50%；当前可移植构建官方 run 几何平均 23.42%、算术平均 29.01%（`alu_chain` 46.82%），历史 native 构建快宿主峰值 28.31%/34.30%（`alu_chain` 55.71%），且随宿主 CPU 波动。稳定 ≥50% 必须使用 ARM64 KVM（`/dev/kvm`）或 Apple Silicon HVF（`kern.hv_support=1`）；本仓库脚本会自动识别并选 `-cpu host`/`apple-m4`。
2. **GitHub 托管 Runner 没有硬件加速**：`ubuntu-24.04-arm` 无 `/dev/kvm`，同 ISA TCG 19.83%/24.32%；`macos-26-arm64` `kern.hv_support=0`。需要外部 ARM64 KVM 主机或真实 Apple Silicon Mac。
3. **真实 macOS 启动未在云主机验证**：本仓库云主机与 GitHub Runner 无 KVM/GPU，且内核/Reims vGPU 条件不足；v0.3 安装脚本已实现 IPSW 校验、非黑截图门禁、serial 抓取和 20 分钟严格判定，但“真实安装到桌面”必须在满足 `docs/install.md` 条件的宿主运行，mock dry-run 不等于真实 macOS 已启动。
4. **NVIDIA 驱动栈**：`nvbridge` 不链接 NVIDIA 专有库，无 GPU 时正常降级；真实 RTX 上会选 discrete NVIDIA、设置 `MESA_VK_DEVICE_SELECT` / `VK_LOADER_DEVICE_SELECT` / `VK_DRIVER_FILES` 并做 CUDA PTX 自检；真实 RTX 路径未在云端实测。
5. **Stela**：`extras/stela-vm-uefi/` 仅是可选的 x86_64 Stela VM 启动实验，与 macOS 启动链无关；v0.3 Release 不再附带 Stela EFI/镜像。
6. **许可证**：项目 GPL-2.0；QEMU 补丁与 Stela 补丁沿用上游；`nvbridge` GPL-2.0-or-later；`gpu-tcg` 见其 `COPYING`。
