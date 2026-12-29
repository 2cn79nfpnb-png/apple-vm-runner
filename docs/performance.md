# 性能实测口径与优化记录

基准是 `bench/suite.S` 里的同一份 ARM64 机器码：

- `alu_chain`：依赖 ALU 链（5 条指令/迭代：`add/add/eor/add/add.lsr` + 计数/分支），200M 迭代
- `alu_ilp`：4 条独立 `add` + `subs`/`b.ne`，200M 迭代
- `branch`：xorshift + 数据相关条件分支 + 计数/分支，100M 迭代
- `neon`：4 条独立 `mla v?.4s, v1.4s, v2.4s` + `subs`/`b.ne`，100M 迭代
- `fp`：4 条独立标量 `fadd d?, d?, d5`（初值 1.0，d5=0.5）+ `subs`/`b.ne`，5M 迭代（共 20M 次 double 加法）
- `memcpy`：32 KiB 块循环（`ldp q0,q1` / `ldp q2,q3` / `stp` 各两次，共 64 B/内层迭代 × 512 × 16384 = 512 MiB）

计时用 guest 内 `cntvct_el0` / `cntfrq_el0`（QEMU virt 默认 62.5 MHz，vmapple 为 24 MHz；日志会打印实际 `freq`，换算成秒，不假设固定频率）。

- **被测算器**：`ubuntu-24.04`（x86-64）上的 QEMU（Reims fork + apple-m4 补丁），`-machine virt -cpu apple-m4 -m 256M`，TCG。
- **原生对照**：`ubuntu-24.04-arm`（GitHub 的 ARM64 Runner）直接运行同一份汇编（`-DNATIVE` 静态 ELF）。
- 百分比定义：`原生耗时 / QEMU 耗时 × 100%`。越大越好；50% 意味着 QEMU 耗时不超过原生的 2 倍。
- **宿主噪声**：GitHub 托管 x86 Runner 的 CPU 型号不同（实测出现过 Xeon 6975P、Xeon Platinum 8370C、EPYC 9V45/9V74、EPYC 7763 等），同一份 QEMU 的耗时相差可达 1.3–2.8 倍；跨 run 比较百分比时必须看宿主型号。做优化决策请用 `.github/workflows/perf-ab.yml` 在同一次 job 内交替 A/B。

## 本轮落地的优化

1. **`patches/qemu/0002-tcg-fp64-exact-fastpath.patch`**（`fpu/softfloat.c`）
   - QEMU 原有硬浮点快速路径只在 `float_flag_inexact` 已经置位时启用；`1.0 + 0.5` 这类精确加法不会置 INEXACT，因此每次都走完整 softfloat。
   - 新路径：`float_round_nearest_even` 且两个输入都是有限正规数时，用宿主 double 做一次加法；若结果也是有限正规数，用 TwoSum 误差判定是否精确；不精确时按 IEEE-754 语义置 `float_flag_inexact` 后直接返回宿主结果。零、次正规、Inf/NaN、溢出或非默认舍入模式全部回退原 softfloat。
   - 效果（官方 `m4-reims-qemu`）：`fp` 从基线 0.2278 s 降到 0.041–0.072 s（约 3.2–5.5 倍，取决于宿主），`fp` 占原生从 1.29% 提升到 4–7.6%；对真实程序中常见的非精确 double 加法同样生效（不再只限于精确和）。

2. **`patches/qemu/0003-tcg-optimize-bounded-global-forwarding.patch`**（`tcg/optimize.c`）
   - 在 TCG 优化器内对 guest global（AArch64 GPR/向量寄存器等 env 槽）做**有界**延迟写回与读转发：把写 global 重定向到新的 EBB 临时量，同一 EBB 内后续读直接复用；在 `br/brcond/call/exit_tb/goto_tb/qemu_ld/qemu_st/set_label` 和显式 env 访问前统一写回；最多同时保留 4 个未写回值（`TCG_GLOBAL_MAX_PENDING`），超限按游标刷出一个，避免宿主寄存器压力失控。
   - 正确性边界：保守地在所有可能离开 EBB、调用 helper、访问 guest 内存或显式 env 的指令前 flush；折叠成 copy-of-global 的结果会被解除转发关联。已在 `verify.elf`（校验和 `0xafe9abc4203f670f`）和整套基准上验证；尚未替代 QEMU 全量测试套。

3. **构建标志（`m4-reims-qemu`）**
   - `--extra-cflags="-O3 -march=x86-64-v3 -g0 -fzero-call-used-regs=skip -fno-stack-protector -fno-plt -fcf-protection=none"`（v0.3 起改为可移植的 `x86-64-v3`；`objdump` 检查无 AVX-512 zmm，仅允许运行时 CPUID 分发的 `xbzrle_encode_buffer_avx512` 等 avx512 符号）。
   - QEMU 11 默认给所有对象加 `-fzero-call-used-regs=used-gpr`（每次函数返回前清零用过的 GPR）和 `-fstack-protector-strong`；TCG 热路径每秒调用海量 helper，这两项开销显著。关闭后，历史官方 run 从 21.13% 提升到 28.31%（几何平均，宿主也不同，属观测值而非严格同机结论）；v0.3 可移植构建 run 52533242450 为 23.42%/29.01%。
   - 注意：历史 `-march=native` 产物绑定构建机 ISA（带 AVX-512 的 Xeon 上构建的二进制在缺少 AVX-512 的 EPYC 7763 上会 `SIGILL`）；v0.3 起 Release 默认使用 `x86-64-v3` 可移植构建，不再有此绑定（仍需 Haswell 级 AVX2/FMA/BMI2 CPU）。

## 同机 A/B 排除宿主噪声后的实验结论（`.github/workflows/perf-ab.yml`，8 轮交替取中位数）

- **PGO**（`-fprofile-generate` 跑一遍 benchmark → 同构建目录 `-fprofile-use`）：`1.000x/0.995x/…`，几何平均 **0.979x（更慢 2%，fp 慢 14%）** → 不采用。
- **LTO**（`--enable-lto`）：几何平均 **0.940x（慢 6%，alu_ilp/neon 慢 11–13%）** → 不采用。
- **no-PIE**（`--disable-pie` + `-no-pie`）：几何平均 **1.015x**，除 fp 噪声外逐项 1.000–1.003x，基本中性 → 不采用（保留 PIE）。
- **`TCG_GLOBAL_MAX_PENDING=8`**：逐项与 4 基本一致（alu_ilp 0.416 s vs 0.415 s）→ 保持 4。
- **Clang 18**：跨 job 数据慢约 1.5 倍，不采用（GCC 13）。
- **`-accel tcg,thread=single|multi|default`**：同机同二进制 9 轮，三项差异 <2%（噪声级）→ 用默认。

（同一批实验也确认：跨 job 的“提速 10%”可能只是宿主从 EPYC 换成 Xeon 6975P 的差异，因此本仓库只把同机 A/B 作为调参依据。）

## 为什么纯 TCG 在 x86 上不能全项 50%

`bench/suite.S` 的原生对照是 4 宽以上、带乱序执行/多 FP 流水线的 ARM64 服务器核（Neoverse）或 Apple M 系核；而 x86 上的 TCG 是“逐 guest 指令翻译成多条 host 指令 + softmmu TLB 检查 + helper 调用”的 JIT：

- 延迟受限的 `alu_chain` 可以到 55.71%（只要打断依赖链的指令开销低于原生延迟差就能超过 50%）。
- 峰值吞吐项（`alu_ilp` 4 条独立整数、`fp` 4 条独立双精度）要求每个 guest 周期发射多条操作，而 TCG 每条 guest 指令至少 1 条 host 指令且单线程顺序执行，理论极限就在 15–25% 量级；`fp` 实测 4–7.6% 已是 fast path + helper 调用开销很低的结果。
- `memcpy` 是 128-bit guest load/store 软 MMU 路径，33.59%（快宿主）受 TLB 检查和 host load/store 数量限制。
- 因此本仓库把每个 benchmark 的真实百分比写进 `benchmark-percent` artifact，不用空载/单点数据凑指标；**需要稳定 ≥50% 时在 Apple Silicon HVF 或 arm64 KVM 宿主运行同一个 `-cpu host`（arm64）VM**，本仓库的 QEMU 补丁和脚本在两种环境都可用。

## 关于 GPU 半虚拟化为何是“加速”

Apple GPU 没有公开的指令集/寄存器文档，逐条模拟既不完整也极慢。Reims 把 guest 的 Metal 调用通过 `reims-graphics-pci` 半虚拟化设备转发给宿主的 Vulkan 驱动（NVIDIA 独立显卡优先），因此 guest 里的 Metal 真正落到 RTX 上执行。`gpu-tcg` 的预解码实验只验证了“解码吞吐可达 CPU 解释的 7.7×”，尚未接入 TCG，不把它算作已交付的 GPU 加速。
