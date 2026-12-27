# 性能实测口径

基准是 `bench/suite.S` 里的同一份 ARM64 机器码：

- `alu_chain`：5 条依赖 ALU 指令/迭代 × 200M
- `alu_ilp`：4 条独立 ALU 指令/迭代 × 200M
- `branch`：依赖分支 × 100M
- `neon`：NEON 乘加/加法 × 100M
- `fp`：5 点 FP 累加依赖链 × 5M
- `memcpy`：32 KiB `memcpy` × 16384

计时用 guest 内 `cntvct_el0` / `cntfrq_el0`（QEMU virt 默认 62.5 MHz，vmapple 为 24 MHz；日志会打印实际 `freq`，换算成秒，不假设固定频率）。

- **被测算器**：`ubuntu-24.04`（x86-64）上的 QEMU（Reims fork + apple-m4 补丁），`-machine virt -cpu apple-m4`，TCG 多线程。
- **原生对照**：`ubuntu-24.04-arm`（GitHub 的 ARM64 Runner）直接运行同一份汇编（`-DNATIVE` 静态 ELF）。
- 百分比定义：`原生耗时 / QEMU 耗时 × 100%`。越大越好；50% 意味着 QEMU 耗时不超过原生的 2 倍。

如实预期：纯指令翻译不可能在 x86 宿主上达到原生 50% 以上。本仓库把每个 benchmark 的真实百分比写进 `benchmark-percent` artifact，不用空载/单点数据凑指标。需要 ≥50% 时，在 Apple Silicon HVF 或 arm64 KVM 宿主上运行同一个 `-cpu apple-m4` VM。

## 关于 GPU 半虚拟化为何是“加速”

Apple GPU 没有公开的指令集/寄存器文档，逐条模拟既不完整也极慢。Reims 把 guest 的 Metal 调用通过 `reims-graphics-pci` 半虚拟化设备转发给宿主的 Vulkan 驱动（NVIDIA 独立显卡优先），因此 guest 里的 Metal 真正落到 RTX 上执行。`gpu-tcg` 的预解码实验只验证了“解码吞吐可达 CPU 解释的 7.7×”，尚未接入 TCG，不把它算作已交付的 GPU 加速。
