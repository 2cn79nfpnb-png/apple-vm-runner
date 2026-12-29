# 安装与自动化计时

## Host 要求

| 宿主 | CPU 模型 | GPU 半虚拟化 | 说明 |
|---|---|---|---|
| Apple Silicon Mac（macOS 26+） | `host`（HVF） | Reims vGPU（Metal） | 本安装脚本仅支持 Linux；macOS 请用 Reims 自己的 .dmg/App |
| arm64 Linux + KVM（Linux 7.2+、`/dev/kvm`、`/dev/udmabuf`） | `host`（KVM，真实 ARM 核） | Reims vGPU（Vulkan/NVIDIA） | 同架构 KVM，硬件虚拟化，性能路径；`nvbridge` 自动写 `-cpu host` |
| x86-64 Linux（Linux 7.2+、`/dev/udmabuf`） | `apple-m4`（TCG） | Reims vGPU（Vulkan/NVIDIA） | 能启动；微基准几何平均 21–28%（宿主而异），`alu_chain` 最高 55.7%，峰值吞吐项达不到 50% |
| Windows（Hypervisor Platform） | `apple-m4`（TCG，arm64 guest） | Reims vGPU（Vulkan/NVIDIA） | 本脚本仅支持 Linux；Windows 用 Reims 自身命令 |

Reims 的 Linux vGPU 要求内核 7.2+；Ubuntu 24.04 自带 6.8/6.14 需要升级内核，或使用 Ubuntu 26.04。NVIDIA 显卡建议 `vm.max_map_count` 调高（Reims doctor 会给建议值）。

## 自动安装（除下载 ≤20 分钟）

```bash
# 本地已有 IPSW 时，下载完全不计入计时
sudo sysctl -w vm.max_map_count=1048576   # NVIDIA 可选
./scripts/install-reims-macos.sh \
  --ipsw /path/to/UniversalMac_26.6.2_25G83_Restore.ipsw \
  --vm macos-m4 --headless --recreate --enforce-20min
```

脚本流程：探测宿主 → 拉取/解压 Reims nightly → `reims-ctl doctor` → 预取 Ambrosia（不计时）→ `reims-ctl create --ipsw ... --graphics reims-vgpu --cpus N --memory 8G`（计时开始）→ `nvbridge apply VM`（写入 NVIDIA GPU + `-cpu host`/`apple-m4` 按架构自动选）或回退为按架构只设 CPU → `reims-ctl start --headless`（首启恢复/重启由 Reims 自动等待）→ 截图 → 输出 `install_time_seconds` 与 `within_20_minutes=yes/no`。复用已有 VM、截图失败、doctor 失败或 `--enforce-20min` 下非新 VM 都不会判为 `yes`。

- 传 `--ipsw /path/to/file.ipsw` 时计时从 `create` 开始，**不包含 IPSW 下载**；Ambrosia 固件在计时前预取。
- 不传本地路径（`--ipsw latest` 或版本号）时计时包含 Apple 下载，报告里会明确标注。
- `--enforce-20min` 在超过 1200 s、doctor 失败、截图失败或未用 `--recreate` 复用旧 VM 时返回非零，可用于验收。

`scripts/install-reims-macos.sh --ipsw ...` 的计时结果会写入 `~/.cache/apple-vm-runner/<vm>-install-report.txt`，请把真实运行结果贴到 issue/README，不要把未跑过的数字写成实测。
