# 实测结果（GitHub Actions，2026-12-28）

所有数字来自仓库公开的 Actions artifact，不是估算。

## 1. Apple M4 CPU 模型（QEMU TCG on x86-64）

- 工作流：`m4-reims-qemu`，运行 [52290404738](https://github.com/2cn79nfpnb-png/apple-vm-runner/actions/runs/52290404738)（最新）与 [52287436848](https://github.com/2cn79nfpnb-png/apple-vm-runner/actions/runs/52287436848)。
- 构建：Reims QEMU fork `3a2c4990` + `patches/qemu/0001-...patch`，`-cpu help` 出现 `apple-m1`…`apple-m4-e`。
- `verify.elf` 在 `-machine virt -cpu apple-m4` 下运行通过：`verify_checksum 0xafe9abc4203f670f`。
- 基准：`bench/suite.S` 同一份 ARM64 机器码；原生对照是 `ubuntu-24.04-arm` (Neoverse) 同代码静态 ELF。

| benchmark | 原生 Runner (s) | QEMU apple-m4 TCG (s) | 占原生 |
|---|---:|---:|---:|
| alu_chain | 0.235896 | 1.095648 | 21.53% |
| alu_ilp | 0.106029 | 1.095316 | 9.68% |
| branch | 0.261610 | 1.161746 | 22.52% |
| neon | 0.117862 | 0.295866 | 39.84% |
| fp | 0.002949 | 0.227831 | 1.29% |
| memcpy | 0.020322 | 0.076311 | 26.63% |

- **几何平均 13.64%，算术平均 20.25%，无一项 ≥50%。**（同工作流前一次运行 52287436848 为几何平均 24.68%，其中 alu_chain 64.26%、neon 56.68% 超过 50%；两次 x86 Runner 宿主性能/负载不同，QEMU 时间相差约 2.8 倍，原生对照稳定在 0.236/0.107/0.262/0.118/0.00295/0.0203 s。）
- 结论：**x86-64 上的纯 TCG 达不到整体 50%**，不伪造指标。50% 路径是 Apple Silicon HVF 或 arm64 KVM 的硬件虚拟化（脚本与 `nvbridge` 在 arm64 自动使用 `-cpu host`，不再套 TCG 模型）。

## 2. 原生 Apple Metal 基准（历史 Runner 结果）

`gpu-tcg/results.json`（已随仓库保存）来自此前 `macos-15`（Apple M1 Virtual，Apple Paravirtual Metal）Runner：AArch64 预解码器 100 万条指令校验 0 差异，Metal 批量 0.79 ns/指令 vs CPU 6.8 ns/指令（约 7.7×）。它是纯模拟方向的实验，**尚未接入 TCG**，不计入 CPU 性能百分比。

## 3. Reims 宿主与安装前置（ubuntu-26.04 Runner）

`reims-host` job 实测：
- Runner 内核 Linux 7.0 (< Reims vGPU 要求的 7.2)，`/dev/kvm` 与 `/dev/udmabuf` 存在但 runner 用户不在 kvm 组（Permission denied）；Runner 无 GPU/Vulkan。
- 因此 GitHub 托管 Runner 不能直接启动 Reims vGPU 的 macOS 桌面；`install-reims-macos.sh` 面向满足条件的本机/自托管宿主（Linux 7.2+、kvm 组、Vulkan NVIDIA；或 Apple Silicon macOS 26+）。
- `nvbridge` 在无 NVIDIA 的 Runner 上按设计降级：识别 lavapipe、`nvidia_vulkan: unavailable`、`cuda-bench: unavailable`；真实 NVIDIA 路径需在有 RTX 的机器上运行（测试命令：`nvbridge probe && nvbridge apply <vm> && nvbridge cuda-bench --require`）。

## 4. 自动安装脚本逻辑验证

`installer-dryrun` 工作流（[52290404858](https://github.com/2cn79nfpnb-png/apple-vm-runner/actions/runs/52290404858)）用 mock `reims-ctl` 跑完 `install-reims-macos.sh` 全流程：创建参数、`-cpu apple-m4` 回退、`--headless` start、本地 IPSW 排除下载计时、报告文件、`within_20_minutes=yes` 均通过。真实 macOS 安装 20 分钟计时需要在符合条件的宿主上运行脚本产生（当前云主机无 KVM/GPU/内核 7.2，无法真实跑完）。

## 5. Stela VM-only UEFI

工作流 `stela-vm-uefi` 构建产出 `stela-vm.efi`（27,993,088 bytes）与 64 MiB FAT32 `stela-vm-uefi.img`；OVMF 加载后串口日志包含 `STELA VM-ONLY UEFI` 标记，自带 ARM64 测试内核的 `xtask boot run` 报告 `"scenario": {"passed": true}`（xtask 用退出码 33 表示场景通过）。最终 artifact 见 [run 52292711654](https://github.com/2cn79nfpnb-png/apple-vm-runner/actions/runs/52292711654)。
