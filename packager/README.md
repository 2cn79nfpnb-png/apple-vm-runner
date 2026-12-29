# macapp-pack：把 macOS `.app` / `.dmg` 打成单文件启动器（Windows / Linux）

`macapp-pack` 把 macOS 应用包与一个自解压启动器、一份清单合并成一个可执行文件：

- Windows：`Hello.exe`
- Linux：`Hello`（静态 ELF）

启动器运行时把载荷解到本机缓存目录，再通过 [Reims vGPU](https://github.com/steelbrain/reims-vgpu)（`reims-ctl`）把载荷送进 arm64 Apple Silicon macOS 虚拟机的只读光盘 `Files`（挂载于 `/Volumes/Files`）。

> **它不是 Windows 原生转译器**：应用仍运行在 Reims 的 arm64 macOS 虚拟机里（QEMU `vmapple` 机器，Apple Silicon 客体）。在 x86-64 宿主上客体 CPU 走 QEMU TCG，速度较慢；Reims 的图形设备走宿主 Vulkan 半虚拟化 GPU，不按 Apple GPU 指令逐条模拟。

## 静态分析器做什么

`python3 packager/macapp_pack.py analyze <app|dmg>`（纯标准库，Windows / Linux 均可运行）：

- 解析 `Info.plist`（`CFBundleIdentifier`、`CFBundleExecutable`、`LSMinimumSystemVersion`、`DTPlatformName`）。
- 解析 thin / fat Mach-O：`arm64`、`x86_64`、`arm64_32`、`i386`、`arm` 切片。
- 读取加载命令：`LC_LOAD_DYLIB`、`LC_LOAD_WEAK_DYLIB`、`LC_REEXPORT_DYLIB`、`LC_LOAD_UPWARD_DYLIB`、`LC_BUILD_VERSION`、`LC_VERSION_MIN_MACOSX`、`LC_CODE_SIGNATURE`。
- 扫描字符串与导入：
  - `/System/Library/PrivateFrameworks/*` 私有框架；
  - `_OBJC_CLASS_$_*`、`NSClassFromString`、`NSSelectorFromString`、`dlsym`、`dlopen` 等动态/私有符号；
  - Metal / MetalKit / MetalPerformanceShaders 框架与 `MTL*`、`MTLCreateSystemDefaultDevice` 字符串。
- 输出 warnings：缺少 arm64 切片、私有框架、动态查找、Metal、未签名等。

**边界（如实）**：`.dmg` 目前只做载荷透传，不解析内部内容（manifest 中 `analyzed: false`，warnings 说明）；`.app` 里的嵌套 `.app`/框架按普通文件打包，不逐个 Mach-O 深度分析；私有 API 扫描是启发式字符串/符号匹配，不是完整反汇编或转译。

## 打包

```bash
# 先编启动器（Linux 静态 ELF；Windows 用 MSYS2 UCRT64 gcc）
gcc -O2 -Wall -Wextra -static -o build/macapp-launcher packager/launcher.c

# 把 .app 打成自解压文件
python3 packager/macapp_pack.py pack MyApp.app --name MyApp \
  --launcher build/macapp-launcher --out dist/MyApp

# 把 .dmg 打成自解压文件
python3 packager/macapp_pack.py pack MyApp.dmg --launcher build/macapp-launcher --out dist/MyApp-dmg
```

产物是单个文件（`dist/MyApp` / `dist/MyApp.exe`），末尾追加自定义 raw archive（magic `MACA1\0\0\0`）和 8 字节长度 + 8 字节 footer `MACAPPF1`。

`pack` 生成的内容：

| 条目 | 说明 |
| --- | --- |
| `manifest.json` | 名称、slug、bundle id、arm64 分析结果、warnings、载荷列表、IPSW 默认值 |
| `macapp.conf` | key=value 配置（`name`、`slug`、`vm_name`、`payload`、`ipsw` 等） |
| `README.txt` | 包内说明（首次启动、发送载荷、安装步骤） |
| `payload/<slug>.zip` | `.app` 载荷：应用 bundle + `Install <name>.command` 安装助手 |
| `payload/<slug>.dmg` | `.dmg` 载荷（原样透传） |

## 启动器用法

```text
MyApp --dry-run        # 解压载荷、打印计划，不碰虚拟机（可用于测试/验证）
MyApp --print-plan     # 同上，只打印计划
MyApp --where          # 打印解压目录
MyApp --help
MyApp --version
MyApp --reims-ctl PATH # 指定 reims-ctl / reims-ctl.exe
MyApp --reims-ctl=PATH
MyApp                  # 真实模式
```

解压目录：Windows `%LOCALAPPDATA%\MacAppPackager\pkg-<hash>`；Linux `$XDG_DATA_HOME/macapp-packager/pkg-<hash>`（默认 `~/.local/share/macapp-packager`）。启动器校验归档路径，拒绝绝对路径、`..`、冒号路径。

### 真实模式流程（按 Reims 实际能力）

Reims 的 `reims-ctl send` **只对运行中的 VM 提供文件**（只读光盘 `Files`，单文件 <4 GiB，不收文件夹；再次发送前要在 macOS 弹出光盘）。所以启动器不假装能一键从开机到桌面，而是分两步：

1. **首次运行**：如果 `reims-ctl show <vm>` 失败，启动器执行 `reims-ctl create <vm> --ipsw <ipsw>`（默认 `latest`，约 25 GB，一次缓存），然后提示：
   ```text
   reims-ctl start macapp-<slug>
   ```
   在虚拟机窗口里完成 macOS Setup Assistant（创建用户、可选跳过 Apple ID）。
2. **VM 运行后再次运行同一个 `.exe`**：启动器发现 VM 存在，执行：
   ```text
   reims-ctl send macapp-<slug> <payload>
   ```
   在 macOS 的 Finder → Files（`/Volumes/Files`）里：
   - `.app` 载荷：解压 `payload/<slug>.zip`，双击 `Install <name>.command`，脚本会移除隔离属性、把 `.app` 复制到 `/Applications` 并 `open`。
   - `.dmg` 载荷：直接打开 DMG 按里面的安装器操作。

若 VM 没在运行或上次的 `Files` 光盘未弹出，`send` 会失败，启动器以退出码 3 结束并提示先 `reims-ctl start <vm>` / 弹出光盘。

## Windows 与 Linux 运行验证

CI 工作流 `.github/workflows/macapp-packager.yml` 三个 job：

| job | 环境 | 验证内容 |
| --- | --- | --- |
| `linux-x86_64` | `ubuntu-24.04` | 编译静态 ELF，7 个测试，`Hello --dry-run`；下载 Reims Linux bundle 跑 `reims-ctl --version` / `--help` / `doctor` |
| `windows-x86_64` | `windows-latest` + MSYS2 UCRT64 gcc | 编译 `macapp-launcher.exe`，7 个测试，`Hello.exe --dry-run`；下载 Reims Windows bundle 跑 `reims-ctl.exe --version` / `--help` / `doctor` |
| `windows-exe-on-linux-wine` | `ubuntu-24.04` + `gcc-mingw-w64-x86-64` + `wine64` | 用 MinGW 交叉编出 Windows PE `Hello.exe`，在 Linux 的 Wine 下执行 `--dry-run`，验证 Windows 可执行文件能在 Linux 用户态运行 |

**重要事实**：

- 上游 Reims Windows / Linux 预编译 QEMU **没有**本仓库 `patches/qemu/0001` 添加的命名 `apple-m4` CPU 模型。Windows 路线使用 Reims 自带的 `qemu-system-aarch64`（`vmapple`，arm64 macOS 客体，x86-64 宿主走 TCG）；带 `apple-m4` 命名模型的 QEMU 只在 Linux 侧自行构建验证过。
- GitHub 托管 Runner 没有可用 GPU（Vulkan）/ WHPX 嵌套虚拟化，所以 CI 只验证到打包、解压、CLI `doctor` / 版本 smoke；没有在 CI 上真实启动 macOS 桌面或安装应用。
- 真实启动后的自动化仅到“把载荷送进只读光盘”；解压并双击 `Install .command` 需要用户在 macOS 桌面完成一次（首次还要完成 Setup Assistant）。未实现 guest 内全自动安装/启动。

## 测试

```bash
gcc -O2 -Wall -Wextra -static -o /tmp/macapp-build/macapp-launcher packager/launcher.c
python3 packager/tests/test_packager.py \
  --launcher /tmp/macapp-build/macapp-launcher \
  --artifacts /tmp/macapp-build/artifacts
```

7 个测试覆盖：arm64 `.app` 分析、fat universal 分析、仅 x86 警告、`.dmg` 透传、打包 + zip 内 `Install .command` + `--dry-run`、`--print-plan`、mock `reims-ctl` 首次建 VM / 运行中发送两阶段流程、未知参数与空模板报错。POSIX 下 mock 测试只在 Linux/macOS 运行（Windows 跳过 shell mock）。

## 许可

GPL-2.0（与仓库一致）。
