# 安装与自动化计时

## Host 要求与加速分层

| 宿主 | CPU 模型 | GPU 半虚拟化 | 说明 |
|---|---|---|---|
| Apple Silicon Mac（macOS 26+） | `host`（HVF） | Reims vGPU（Metal） | 本安装脚本仅支持 Linux；macOS 用 Reims 自己的 .dmg/App |
| arm64 Linux + KVM（Linux 7.2+、`/dev/kvm` 可读写、`/dev/udmabuf`） | `host`（KVM，真实 ARM 核） | Reims vGPU（Vulkan/NVIDIA） | **hardware tier**，唯一稳定 ≥50% 的 Linux 路径 |
| arm64 Linux 无 KVM | `apple-m4`（TCG） | Reims vGPU（Vulkan/NVIDIA） | 自动降级为 TCG compatibility；同 ISA TCG 实测几何平均约 19.8% |
| x86-64 Linux（Linux 7.2+、`/dev/udmabuf`） | `apple-m4`（TCG） | Reims vGPU（Vulkan/NVIDIA） | **tcg tier**；微基准几何平均约 20–28%（宿主而异），峰值吞吐项达不到 50% |

Reims 的 Linux vGPU 要求内核 7.2+；Ubuntu 24.04 自带 6.8/6.14 需要升级内核，或使用 Ubuntu 26.04。NVIDIA 显卡建议 `vm.max_map_count` 调高（Reims doctor 会给建议值）。

## 先检查宿主加速能力

```bash
./scripts/host-accel-check.sh
# 输出包含 accel_tier=hardware|tcg、cpu_model=host|apple-m4、kvm/udmabuf 状态
./scripts/host-accel-check.sh --require-hw   # 非硬件虚拟化宿主返回 1
```

## 自动安装（除下载 ≤20 分钟）

```bash
# 本地已有 IPSW 时，下载完全不计入计时
sudo sysctl -w vm.max_map_count=1048576   # NVIDIA 可选
./scripts/install-reims-macos.sh \
  --ipsw /path/to/UniversalMac_26.6.2_25G83_Restore.ipsw \
  --vm macos-m4 --headless --recreate --enforce-20min
```

脚本流程：探测宿主加速层级 → 校验本地 IPSW 是含 `BuildManifest.plist` 的 Apple ZIP → 拉取/解压 Reims nightly → `reims-ctl doctor` → 预取 Ambrosia（不计时）→ `reims-ctl create --ipsw ... --graphics reims-vgpu --cpus N --memory 8G`（计时开始）→ `nvbridge apply VM`（写入 NVIDIA GPU + `-cpu host`/`apple-m4` 按加速层级自动选）或回退为只设 CPU → `reims-ctl start --headless` → 轮询截图并用 `scripts/check-screenshot.py` 拒绝纯黑/损坏 PNG（计算非黑像素比例）→ 抓取 `reims-ctl logs --serial` → 输出 `install_time_seconds` 与 `within_20_minutes=yes/no`。

- 传 `--ipsw /path/to/file.ipsw` 时计时从 `create` 开始，**不包含 IPSW 下载**；Ambrosia 固件在计时前预取。
- 不传本地路径（`--ipsw latest` 或版本号）时计时包含 Apple 下载，报告里会明确标注。
- `--boot-wait SECONDS`（默认 120）控制等待非黑截图的最长秒数，等待时间计入安装计时；`--min-nonblack RATIO`（默认 0.001）控制非黑像素阈值。
- `--require-hw-accel` 在没有 ARM64 KVM/HVF 时直接退出 2；`--enforce-20min` 在超过 1200 s、doctor 失败、截图黑屏/失败或未用 `--recreate` 复用旧 VM 时返回非零（且仍会先写出报告）。
- 报告 `~/.cache/apple-vm-runner/<vm>-install-report.txt` 包含：`accel_tier`、`ipsw_check`、`boot_wait_seconds`、`screenshot_ok`、`screenshot_nonblack_ratio`、`serial_log_ok`、`doctor_ok`、`within_20_minutes`。

注意：本仓库的云主机/GitHub Runner 没有 `/dev/kvm` 或嵌套 HVF，真实 macOS 安装到桌面的 20 分钟实测必须在满足上表条件的宿主上运行；不要把 mock dry-run 当作真实 macOS 已启动。`scripts/test-install-dryrun.sh` 用 mock 覆盖了参数、IPSW 校验、白屏/黑屏判定、serial 抓取和计时逻辑。
