# macapp-pack：把 macOS `.app` / `.dmg` 打成单文件启动器（Windows / Linux）

`macapp-pack` 把 macOS 应用包与一个自解压启动器、一份清单合并成一个可执行文件：

- Windows：`Hello.exe`
- Linux：`Hello`（静态 ELF）

启动器运行时把载荷解到本机缓存目录，再通过 [Reims vGPU](https://github.com/steelbrain/reims-vgpu)（`reims-ctl`）把载荷送进 arm64 Apple Silicon macOS 虚拟机的只读光盘 `Files`（挂载于 `/Volumes/Files`）。

> **它不是 Windows 原生转译器**：应用仍运行在 Reims 的 arm64 macOS 虚拟机里（QEMU `vmapple` 机器，Apple Silicon 客体）。在 x86-64 宿主上客体 CPU 走 QEMU TCG，速度较慢；Reims 的图形设备走宿主 Vulkan 半虚拟化 GPU，不按 Apple GPU 指令逐条模拟。

**目标定位**：本工具的主控宿主是 **x86-64 Windows / Linux**，客体是 **arm64 Apple Silicon macOS**（在 x86 上用 QEMU TCG 全系统模拟 arm64 macOS，GPU 经 Reims vGPU 走宿主 Vulkan）。Apple Silicon 真机原生运行 macOS，不需要这套模拟器；ARM Linux 上的 KVM 虚拟化只是上游 Reims 的另一条更快宿主路径，不是本打包器的主目标。传统 “黑苹果”（OpenCore 在 x86 PC 上引导 x86 macOS）是另一条路线，不能运行 arm64 macOS，也不是本项目的实现方式。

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
  --launcher build/macapp-launcher --output dist/MyApp

# 把 .dmg 打成自解压文件
python3 packager/macapp_pack.py pack MyApp.dmg --launcher build/macapp-launcher --output dist/MyApp-dmg
```

产物是单个文件（`dist/MyApp` / `dist/MyApp.exe`），末尾追加自定义 raw archive（magic `MACA1\0\0\0`）和 8 字节长度 + 8 字节 footer `MACAPPF1`。

`pack` 生成的内容：

| 条目 | 说明 |
| --- | --- |
| `manifest.json` | 名称、slug、bundle id、arm64 分析结果、warnings、载荷列表、IPSW 默认值 |
| `macapp.conf` | key=value 配置（`name`、`slug`、`vm_name`、`payload`、`ipsw`、`installer` 等） |
| `README.txt` | 包内说明（首次启动、发送载荷、安装步骤） |
| `payload/<slug>.zip` | `.app` 载荷：应用 bundle + `Install <name>.command` 安装助手 |
| `payload/<slug>.dmg` | `.dmg` 载荷（原样透传） |

## 启动器用法

```text
MyApp --dry-run          # 解压载荷、打印计划，不碰虚拟机（可用于测试/验证）
MyApp --print-plan       # 同上，只打印计划
MyApp --where            # 打印解压目录
MyApp --help
MyApp --version
MyApp --reims-ctl PATH   # 指定 reims-ctl / reims-ctl.exe（也支持 --reims-ctl=PATH）
MyApp --no-start         # 不自动创建/启动 VM，只对已就绪的 VM 发送载荷
MyApp --timeout SECONDS  # 等待 VM/首次启动的超时秒数，0（默认）表示一直等
MyApp --poll SECONDS     # 轮询间隔，默认 5 秒
MyApp --ipsw VALUE       # 创建 VM 时传给 reims-ctl 的 IPSW（默认取 macapp.conf 的 latest）
MyApp                    # 真实模式：缺 VM 则 create，未就绪则后台 start 并等待，然后 send
```

环境变量：`MACAPP_IPSW` 覆盖 IPSW（优先级低于 `--ipsw`）；`MACAPP_CACHE_DIR` 覆盖缓存根目录；`MACAPP_DEBUG=1` 打印首次启动标记检查结果（stderr）。

### 使用本地 IPSW（不重新下载约 25 GB）

`reims-ctl create --ipsw` 原生支持本地文件路径（路径含 `/`、Windows `\`、或以 `.ipsw` 结尾即可按文件处理，文件必须存在），macapp-pack 会把该值原样传给 `reims-ctl`，不会把 IPSW 拷贝或嵌入 `.exe`：

```bash
# 一次性运行：临时指定本地 IPSW
Hello-windows-x86_64.exe --dry-run --ipsw "D:\ISO\UniversalMac_14.6.1_23G93_Restore.ipsw"
Hello-windows-x86_64.exe --ipsw "D:\ISO\UniversalMac_14.6.1_23G93_Restore.ipsw"

# Linux / macOS
./Hello-linux-x86_64 --ipsw "/path/UniversalMac_14.6.1_23G93_Restore.ipsw"

# 环境变量方式
export MACAPP_IPSW="/path/UniversalMac_14.6.1_23G93_Restore.ipsw"

# 打包时固化本地路径（路径写入 macapp.conf，运行时机器上必须有同路径文件）
python3 packager/macapp_pack.py pack MyApp.app \
  --launcher macapp-launcher-windows-x86_64.exe --output MyApp.exe \
  --ipsw "D:\ISO\UniversalMac_14.6.1_23G93_Restore.ipsw"
```

注意：`--ipsw`/`MACAPP_IPSW` 只在 VM **不存在**、需要 `reims-ctl create` 时生效；如果 `macapp-<slug>` 已存在，要先用 `reims-ctl delete macapp-<slug>` 删除旧 VM（或换 `--name` 生成新 VM 名）再运行。本地 IPSW 省去下载，但 IPSW 仍需是 Reims 支持的 macOS 14+ 版本，且 Reims 恢复流程对 Apple 签名票据/网络的依赖不变（不保证完全离线）。解压目录：Windows `%LOCALAPPDATA%\MacAppPackager\pkg-<hash>`；Linux `$XDG_DATA_HOME/macapp-packager/pkg-<hash>`（默认 `~/.local/share/macapp-packager`）；macOS `~/.local/share/macapp-packager`。启动器校验归档路径，拒绝绝对路径、`..`、冒号路径。

### 真实模式流程（0.3.0 自动启动）

Reims 的 `reims-ctl send` **只对运行中的 VM 提供文件**（只读光盘 `Files`，单文件 <4 GiB，不收文件夹；再次发送前要在 macOS 弹出光盘）。启动器因此按以下顺序做：

1. `reims-ctl list --json` 查询 VM：不存在则执行
   ```text
   reims-ctl create macapp-<slug> --ipsw <ipsw>
   ```
   （默认 `latest`，首次会下载约 25 GB IPSW 并建 VM）。
2. 若 VM 不是运行中或 arm64 首次启动未完成，后台启动 `reims-ctl start macapp-<slug>`（Windows 用 `CreateProcessA` 脱离当前控制台并把输出写到 `<cache>/pkg-<hash>/reims-start.log`；POSIX 用 `fork`+`setsid`），然后轮询 `list --json`：
   - 等状态变为 `running`（或 `paused`）；
   - 等 VM 目录里的 `isc.pre-eacs` 和 `aux.pre-eacs` 两个普通文件都消失（与上游 `reims-ctl` 的 `first_boot::left()` 判定一致；Windows 上 `aux.pre-eacs` 是保留设备名，启动器用 `\\?\` 路径和目录枚举判断真实文件）。
   - 默认 `--timeout 0` 不设超时；`--no-start` 则跳过启动，只检查是否已就绪，未就绪直接以退出码 3 结束。
3. 就绪后执行：
   ```text
   reims-ctl send macapp-<slug> <payload>
   ```
   在 macOS 的 Finder → Files（`/Volumes/Files`）里：
   - `.app` 载荷：解压 `payload/<slug>.zip`，双击 `Install <name>.command`，脚本会移除隔离属性、把 `.app` 复制到目标目录（默认 `/Applications`，可用 `MACAPP_TARGET_DIR` 覆盖；`MACAPP_NO_OPEN=1` 可跳过 `open`）。
   - `.dmg` 载荷：直接打开 DMG 按里面的安装器操作。

若 `send` 失败（例如上次的 `Files` 光盘未在 macOS 弹出、或 VM 状态异常），启动器以退出码 3 结束并提示查看 `reims-start.log` / VM 窗口。首次启动完成后 macOS 仍会进入 Setup Assistant（创建用户等），需要在 VM 窗口里完成一次。

## Windows 与 Linux 运行验证

CI 工作流 `.github/workflows/macapp-packager.yml` 四个 job：

| job | 环境 | 验证内容 |
| --- | --- | --- |
| `linux-x86_64` | `ubuntu-24.04` | 编译静态 ELF；7 个 Python 单测；`Hello --dry-run`；用 `packager/tests/mock_reims.c` 编出的假 `reims-ctl` 跑真实模式全流程（`list --json` → `create` → 后台 `start` → 等 `isc.pre-eacs`/`aux.pre-eacs` 首次启动标记消失 → `send` → `payload delivered`）；下载 Reims Linux bundle 跑 `--version` / `--help` / `doctor`（runner 无 GPU/KVM，doctor 退出码 1）与 `list --json` |
| `windows-x86_64` | `windows-latest` + MSYS2 UCRT64 gcc | 编译 `macapp-launcher.exe` 和 `mock-reims.exe`；7 个单测；mock 真实模式全流程通过（验证 Windows `CreateProcessA` 后台启动、`aux.pre-eacs` 保留名处理）；`Hello.exe --dry-run`；Reims Windows bundle smoke（`doctor` 报 `FAIL vulkan: no GPU found`，退出码 1） |
| `windows-exe-on-linux-wine` | `ubuntu-24.04` + `gcc-mingw-w64-x86-64` + `wine64`（Wine 9.0） | MinGW 交叉编译 Windows PE `Hello.exe` 与 `mock-reims.exe`；Wine 下 `--dry-run` 通过；再用 Windows `Z:\...` 路径跑完整 mock 真实模式（create → 后台 start → 等首次启动完成 → send → `payload delivered`），验证 Windows PE 能在 Linux 用户态跑完整打包流程 |
| `macos-arm64` | `macos-15` + Apple Silicon | 原生 `cc` 编译 launcher 并跑 7 个单测；用 `osacompile` 生成真实 `Greet.app` → `macapp_pack.py pack` → `--dry-run` / `--where` → `ditto -x -k` 解压 → 验证 `Install Greet.command` 可执行且 `bash -n` 通过 → 用 `MACAPP_TARGET_DIR=... MACAPP_NO_OPEN=1` 运行安装脚本 → 验证安装出的 `Greet.app/Contents/MacOS/applet` 存在、可执行且是 Mach-O universal 二进制 |

**重要事实**：

- 上述 mock 真实模式只针对测试用假 `reims-ctl`（`packager/tests/mock_reims.c` 模拟 VM 目录、状态文件和首次启动标记），**不是**真实启动 macOS VM。
- 上游 Reims Windows / Linux 预编译 QEMU **没有**本仓库 `patches/qemu/0001` 添加的命名 `apple-m4` CPU 模型。Windows 路线使用 Reims 自带的 `qemu-system-aarch64`（`vmapple`，arm64 macOS 客体，x86-64 宿主走 TCG）；带 `apple-m4` 命名模型的 QEMU 只在 Linux 侧自行构建验证过。
- GitHub 托管 Runner 没有可用 GPU（Vulkan）/ WHPX 嵌套虚拟化：Linux Runner 还缺内核 7.2+ / `/dev/kvm` / `/dev/udmabuf`，所以两个 `doctor` 都是退出码 1；CI 没有真实启动 macOS 桌面，也没有在真实 Reims VM 里运行过任何 `.app`。
- `macos-arm64` job 验证的是“在真实 macOS 上打包、解压并执行 Install 脚本”，不等同于 Reims 虚拟机启动或应用在客体内运行。
- 真实启动后的自动化仅到“把载荷送进只读光盘”；解压并双击 `Install .command`（以及首次 Setup Assistant）需要用户在 macOS 桌面完成一次。未实现 guest 内全自动安装/启动。

## 测试

```bash
gcc -O2 -Wall -Wextra -static -o /tmp/macapp-build/macapp-launcher packager/launcher.c
python3 packager/tests/test_packager.py \
  --launcher /tmp/macapp-build/macapp-launcher \
  --artifacts /tmp/macapp-build/artifacts
```

7 个测试覆盖：arm64 `.app` 分析、fat universal 分析、仅 x86 警告、`.dmg` 透传、打包 + zip 内 `Install .command` + `--dry-run`、`--print-plan`、mock `reims-ctl` 自动启动/等待首次启动/发送流程、`--no-start` 对 stopped VM 返回 3、`--ipsw` 与 `MACAPP_IPSW` 覆盖、未知参数与空模板报错。测试内的 mock 在 POSIX 用 shell 脚本，在 Windows/macOS CI 另有 `mock_reims.c` 编译的真实可执行文件做全流程验证。

## 许可

GPL-2.0（与仓库一致）。
