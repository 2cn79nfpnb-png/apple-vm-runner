# 实测结果（GitHub Actions，2026-12-28 ~ 2026-12-29）

所有数字来自仓库公开的 Actions artifact，不是估算。

## 1. Apple M4 CPU 模型（QEMU TCG on x86-64）

- 工作流：`m4-reims-qemu`（构建 Reims QEMU fork `3a2c4990` + `patches/qemu/0001..0003`）。
- `verify.elf` 在 `-machine virt -cpu apple-m4` 下运行通过：`verify_checksum 0xafe9abc4203f670f`。
- 基准：`bench/suite.S` 同一份 ARM64 机器码；原生对照是 `ubuntu-24.04-arm`（Neoverse）同代码静态 ELF。
- **GitHub 托管 x86 Runner 的宿主 CPU 型号不同**（Xeon 6975P / Xeon 8370C / EPYC 9V45 / EPYC 7763 等），同一份 QEMU 的耗时跨 run 可差 1.3–2.8 倍。下表把最好的官方 run 与最终代码的慢宿主 run 都列出，不挑一个数掩盖波动。

### 1.0 v0.3 可移植构建（`-march=x86-64-v3`，run 52533242450）

| benchmark | 原生 Runner (s) | QEMU apple-m4 TCG (s) | 占原生 |
|---|---:|---:|---:|
| alu_chain | 0.250592 | 0.535216 | 46.82% |
| alu_ilp | 0.071745 | 0.460212 | 15.59% |
| branch | 0.278993 | 0.759556 | 36.73% |
| neon | 0.125202 | 0.288914 | 43.34% |
| fp | 0.003131 | 0.057568 | 5.44% |
| memcpy | 0.018412 | 0.070486 | 26.12% |

几何平均 **23.42%**、算术平均 **29.01%**；无 ≥50% 项。该二进制用 `-march=x86-64-v3` 构建，`objdump` 里只有运行时 CPUID 分发的 `xbzrle_encode_buffer_avx512` 含 zmm，因此不会在非 AVX-512 的 x86-64-v3 CPU 上执行 AVX-512。下面 1.1 节保留 `-march=native` 的历史对照数据，用于展示优化幅度与宿主波动。

### 1.1 最终代码（`e585db9`）的官方 run

| run | 宿主 | 几何平均 | 算术平均 | ≥50% 项 |
|---|---|---:|---:|---|
| [52333930474](https://github.com/2cn79nfpnb-png/apple-vm-runner/actions/runs/52333930474)（同配置，最快宿主 Xeon 6975P） | Xeon 6975P | **28.31%** | **34.30%** | `alu_chain` 55.71% |
| [52517702747](https://github.com/2cn79nfpnb-png/apple-vm-runner/actions/runs/52517702747)（最终提交 `e585db9`，慢宿主） | EPYC 级 | 21.16% | 26.29% | 无 |
| [52519695736](https://github.com/2cn79nfpnb-png/apple-vm-runner/actions/runs/52519695736)（`e585db9` 重复实测） | Xeon 级 | 19.73% | 24.36% | 无 |

最快宿主 run 52333930474 逐项：

| benchmark | 原生 Runner (s) | QEMU apple-m4 TCG (s) | 占原生 |
|---|---:|---:|---:|
| alu_chain | 0.250589 | 0.449791 | **55.71%** |
| alu_ilp | 0.071478 | 0.414969 | 17.22% |
| branch | 0.279979 | 0.645685 | 43.36% |
| neon | 0.125204 | 0.259252 | 48.29% |
| fp | 0.003131 | 0.041067 | 7.62% |
| memcpy | 0.018422 | 0.054847 | 33.59% |

最终提交 e585db9 的 run 52517702747 逐项（同一份源码、慢宿主）：

| benchmark | 原生 Runner (s) | QEMU apple-m4 TCG (s) | 占原生 |
|---|---:|---:|---:|
| alu_chain | 0.235894 | 0.533322 | 44.23% |
| alu_ilp | 0.106408 | 0.529529 | 20.09% |
| branch | 0.262447 | 0.867359 | 30.26% |
| neon | 0.117887 | 0.316423 | 37.26% |
| fp | 0.002948 | 0.071740 | 4.11% |
| memcpy | 0.020366 | 0.093417 | 21.80% |

### 1.2 优化前后时间线

| 阶段 / run | 改动 | 几何平均 | 算术平均 | 说明 |
|---|---|---:|---:|---|
| 52290404738（2026-12-28 基线） | 仅 0001（apple-m4 模型） | 13.64% | 20.25% | fp 1.29%（0.2278 s） |
| 52332475309 | + 0002 精确加法 fast path（第一版）+ 0003 全局转发 | 21.13% | 25.40% | fp 4.44%（0.0666 s，3.4×） |
| 52333930474 | 关闭 QEMU 热路径 hardening（`-fzero-call-used-regs=skip -fno-stack-protector ...`） | **28.31%** | **34.30%** | alu_chain 55.71%，neon 48.29% |
| 52512432531 | PGO 实验（同机 A/B 证明无益，已撤） | 22.18% | 27.67% | 慢宿主；fp 退化 |
| 52517702747 | 最终工作流（e585db9，0002 扩展到不精确正规加法） | 21.16% | 26.29% | 慢宿主，作为最终代码样本 |

- **结论：x86-64 上的纯 TCG 无法全项 ≥50%**，不伪造指标。延迟受限的 `alu_chain` 可超过 50%（55.71%）；`alu_ilp`/`fp` 等峰值吞吐项受 TCG 每 guest 指令多条 host 指令 + softmmu 边界限制，理论上限在 15–25% / 个位数百分比。稳定 ≥50% 的路径是 Apple Silicon HVF 或 arm64 KVM 硬件虚拟化（脚本与 `nvbridge` 在 arm64 自动使用 `-cpu host`）。
- 官方 artifact 用 `-march=native` 构建，绑定构建机 ISA；例如 Xeon 6975P 上构建的二进制在 EPYC 7763 上会 `SIGILL`（本轮同机 A/B 实验复现了 core dump）。跨机分发请用 `-march=x86-64-v3` 等目标指令集重新构建。

## 2. 同机 A/B 实验（`perf-ab` workflow，排除宿主差异）

下载两个已有 QEMU artifact，在同一个 Runner 上交替跑 8 轮基准取中位数。`speedup = A_time / B_time`，>1 表示 B 更快。

| B 相对 A | 几何平均 | 逐项要点 | 结论 |
|---|---:|---|---|
| PGO（`-fprofile-generate` → `-fprofile-use`） | **0.979x** | fp 0.876x（慢 14%），其余 0.995–1.006x | 不采用 |
| LTO（`--enable-lto`） | **0.940x** | alu_ilp 0.886x、neon 0.900x、alu_chain 0.937x | 不采用 |
| no-PIE（`--disable-pie -no-pie`） | **1.015x** | 除 fp 噪声外 1.000–1.003x | 不采用（中性） |
| `TCG_GLOBAL_MAX_PENDING=8` | ≈1.000x | alu_ilp 0.416 s vs 0.415 s | 保持 4 |
| `-accel tcg,thread=single/multi/default` | <2% 差异 | 同一二进制 9 轮 | 用默认 |
| Clang 18（跨 job） | 慢约 1.5× | 未做同机 | 不采用 |

## 3. 原生 Apple Metal 基准（历史 Runner 结果）

`gpu-tcg/results.json`（已随仓库保存）来自此前 `macos-15`（Apple M1 Virtual，Apple Paravirtual Metal）Runner：AArch64 预解码器 100 万条指令校验 0 差异，Metal 批量 0.79 ns/指令 vs CPU 6.8 ns/指令（约 7.7×）。它是纯模拟方向的实验，**尚未接入 TCG**，不计入 CPU 性能百分比。

## 4. Reims 宿主与安装前置（ubuntu-26.04 Runner）

`reims-host` job 实测：
- Runner 内核 Linux 7.0 (< Reims vGPU 要求的 7.2)，`/dev/kvm` 与 `/dev/udmabuf` 存在但 runner 用户不在 kvm 组（Permission denied）；Runner 无 GPU/Vulkan。
- 因此 GitHub 托管 Runner 不能直接启动 Reims vGPU 的 macOS 桌面；`install-reims-macos.sh` 面向满足条件的本机/自托管宿主（Linux 7.2+、kvm 组、Vulkan NVIDIA；或 Apple Silicon macOS 26+）。
- `nvbridge` 在无 NVIDIA 的 Runner 上按设计降级：识别 lavapipe、`nvidia_vulkan: unavailable`、`cuda-bench: unavailable`；真实 NVIDIA 路径需在有 RTX 的机器上运行（测试命令：`nvbridge probe && nvbridge apply <vm> && nvbridge cuda-bench --require`）。

## 5. 自动安装脚本逻辑验证

`installer-dryrun` 工作流（run [52332475291](https://github.com/2cn79nfpnb-png/apple-vm-runner/actions/runs/52332475291)）用 mock `reims-ctl` 跑完 `install-reims-macos.sh` 全流程：创建参数、`-cpu apple-m4` / arm64 `host` 回退、`--headless start`、本地 IPSW 排除下载计时、截图与 doctor 校验、报告文件、复用旧 VM 不判 `within_20_minutes=yes`、`--enforce-20min` 拒绝旧 VM 均通过。真实 macOS 安装 20 分钟计时需要在符合条件的宿主上运行脚本产生（当前云主机无 KVM/GPU/内核 7.2，无法真实跑完）。

## 6. Stela VM-only UEFI（v0.3 起移至 `extras/stela-vm-uefi`，可选，不参与 macOS 启动）

工作流 `stela-vm-uefi` 构建产出 `stela-vm.efi`（27,993,088 bytes）与 64 MiB FAT32 `stela-vm-uefi.img`；OVMF 加载后串口日志包含 `STELA VM-ONLY UEFI` 标记，自带 ARM64 测试内核的 `xtask boot run` 报告 `"scenario": {"passed": true}`（xtask 用退出码 33 表示场景通过）。最终 artifact 见 [run 52292711654](https://github.com/2cn79nfpnb-png/apple-vm-runner/actions/runs/52292711654)（历史记录；v0.3 Release 不再附带）。说明：`vm` feature 通过 `cfg` 去掉了物理 GPU 栈（`gpu::stack::start_kernel` 不编入），裸机 install/host-check/storage-check 选项在运行时被拒绝，但对应代码仍编译在镜像里（未做逐函数裁剪）。


## 5. 硬件虚拟化探测（2026-12-29）

为了确认“换一个 GitHub 托管 Runner 能否拿到硬件虚拟化加速”，做了两次实测：

- **`ubuntu-24.04-arm`（run 52525491150）**：Neoverse-N2 4 vCPU，有 `/dev/udmabuf`，**没有 `/dev/kvm`**。在同 ISA 的 ARM64 宿主上构建并运行同一份打过 0001/0002/0003 补丁的 QEMU TCG，一轮 `apple-m4` 套件耗时：`alu_chain` 0.7352 s、`alu_ilp` 0.7363 s、`branch` 0.6816 s、`neon` 0.4043 s、`fp` 0.0524 s、`memcpy` 0.0764 s；对比同类型 ARM64 Runner 的原生（run 52519695736）为 34.12% / 9.70% / 40.95% / 31.01% / 5.99% / 24.11%，几何平均 19.83%、算术平均 24.32%。**同 ISA 的 TCG 并不会自动更快**（ARM64 的 TCG 后端生成代码效率与 x86-64 宿主同一量级），仍达不到 50%。
- **`macos-26-arm64`（run 52524836267 的 macos26-probe，job 162503164269）**：Apple M1 (Virtual)，3 vCPU，8 GB；`kern.hv_support=0`，即 GitHub 托管的 macOS Runner 没有暴露 Hypervisor.framework（无法嵌套 HVF），不能拿它跑 `-accel hvf` 加速，只能继续走 TCG。
- 结论：GitHub 托管 Runner 都不提供可用的 KVM/HVF；要稳定 ≥50% 必须使用允许嵌套虚拟化的 ARM64 KVM 云主机/裸金属，或自己的 Apple Silicon Mac（HVF）。本仓库的 `install-reims-macos.sh` 在 arm64 上会自动选 `-cpu host`，无需改代码。
