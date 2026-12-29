# Stela VM-only UEFI（可选组件，不参与 macOS 启动）

这是 Stambha/Stela 的 x86_64 UEFI 引导器补丁，**不是 macOS 的 bootloader**。
macOS arm64 由 Reims QEMU 的 `vmapple` 机器模拟 Apple 固件（IPSW 内的 iBoot/LLB 等）启动，
本目录与 macOS VM 启动链没有调用关系。

保留它仅为独立实验/可选的 x86_64 Stela VM 启动测试；v0.3.0 起不再放入默认 Release 资产。
构建工作流：`.github/workflows/stela-vm-uefi-optional.yml`（原 `stela-vm-uefi.yml`）。
