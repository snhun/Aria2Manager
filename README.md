# Aria2Manager / Aria2 管理器

## 中文介绍

**Aria2Manager** 是一款基于 [alexhua/Aria2-Manager](https://github.com/alexhua/Aria2-Manager) 与 [phuslu/taskbar](https://github.com/phuslu/taskbar) 从第一性原理重构的 **Windows 超轻量纯 C (Win32 API) Aria2 后台管理器**。单文件、绿色免安装：除用户主动勾选「开机自启动」写入当前用户 `HKCU` 注册表外，所有读写严格限定在程序自身目录内。

### 三句话看懂它是怎么工作的

1. **无黑框托管**：`aria2c.exe` 本身是命令行程序，直接运行会挂着一个黑框（`conhost.exe`）。管理器用 Win32 `CREATE_NO_WINDOW` 静默启动它，并把它装进操作系统内核的 **Job Object**——就算管理器被强杀，系统也会顺手收掉子进程，绝不留僵尸进程。
2. **退出不丢进度**：下载进度平时缓存在 `aria2c` 内存里，强杀会丢数据。当你点「退出」或 Windows 关机时，管理器先通过本机 `127.0.0.1` JSON-RPC 通知 `aria2c` 优雅刷盘 `aria2.session`，超时再兜底强杀，全流程严格控制在 Windows 5 秒关机红线以内。
3. **平时零存在感**：纯 C11 + Win32 API、零第三方运行时依赖，启用 Windows 10/11 EcoQoS 效率模式、按需加载并立即卸载 `winhttp.dll`、操作后自动归还空闲工作集，常驻内存仅约 **0.5–1.5 MB**，空闲 CPU **0%**。

### 核心特性

- **开箱即用、可控启停与智能恢复**：自动加载同目录 `aria2.conf`（自动补建缺失的 `input-file` 空会话文件并预创建 `save-session` 父目录）；缺少 `aria2c.exe` 时即时弹出启动提醒并在托盘悬停标明状态；子进程闪退采用指数退避（1s → 2s → 4s → 8s → 16s，上限 30s，连续 5 次熔断停手并在托盘明确标示「已暂停自动重启」）；一旦修改并保存 `aria2.conf`，处于退避或熔断状态的进程会立即重置并重试。托盘支持手动「停止 Aria2 / 启动 Aria2 / 重启 Aria2」，重复双击程序会唤醒已有实例弹出托盘提示。
- **降级状态透明可见**：若 `aria2.conf` 未开启 `enable-rpc` 或开启了 `rpc-secure=true`（管理器只走明文回环 HTTP），启动气泡、托盘悬停提示与右键菜单状态栏都会明确标出降级原因，绝不静默退化为强杀。
- **极速日志查看器 (`aria2.log`)**：双击托盘秒开/秒关，浅色/深色主题实时跟随系统与 Per-Monitor V2 DPI；状态栏实时显示文件大小、行数与「跟随中 / 已暂停」；每秒增量读取末尾 64 KB、自动换行并内嵌逻辑行号 `[0001]`，超出阈值按整行裁掉最旧日志以始终保留最新行；支持 **`Ctrl+A` 全选**、**`F5` 立即刷新**、**`Esc` 秒关释放内存**，以及一键清空、复制全部与跳到最新；同一会话内记忆窗口位置与大小（仅存内存，不写磁盘）。
- **多镜像一键更新 BT Tracker**：托盘点击即可异步拉取最新 Tracker 列表，内置 3 个 HTTPS 镜像源自动回退（`cf.trackerslist.com` → `fastly.jsdelivr.net` → `raw.githubusercontent.com`），仅放行 Aria2 支持的 5 种 BT 协议（`http`/`https`/`udp`/`ws`/`wss`）并在镜像循环内即时校验（自动跳过 HTTP 200 HTML 拦截页），O(N) 哈希去重后原子替换 `aria2.conf` 中的 `bt-tracker=` 并通过本机 JSON-RPC 立即热生效。
- **事件驱动配置监听与日志轮转**：基于操作系统目录变更通知（事件驱动 + 250 ms 防抖，零轮询）监听 `aria2.conf`，改动后无需重启管理器；需要重启 `aria2c` 才能生效时，托盘悬停与菜单会自动提示「应用新配置」。`aria2.log` 超过 8 MB 时在下次启动前自动轮转为 `aria2.log.1`。
- **绿色可诊断**：仅在发生未捕获崩溃时才会在同目录创建 `crashdumps\` 写入 minidump（自动保留最近 2 份，下次启动弹窗提示，平时不生成空目录）。

### 30 秒快速上手

1. 在任意新建文件夹中放入三个文件：
   - `Aria2Manager.exe`（本程序）
   - `aria2c.exe`（Aria2 官方主程序）
   - `aria2.conf`（可直接复制本仓库的 `aria2.conf.example` 并重命名为 `aria2.conf`，按需修改 `dir=` 下载目录）
2. 双击运行 `Aria2Manager.exe`，右下角出现托盘图标即代表 `aria2c` 已在后台运行。
3. **常用操作**：
   - **双击托盘图标**：秒开 / 秒关实时日志窗口（窗口内支持 `Ctrl+A` 全选、`F5` 刷新、`Esc` 关闭）。
   - **右键托盘图标**：打开下载目录、编辑配置、一键更新 BT Tracker、启动/停止/重启 Aria2、清空日志、开关开机自启动。

### 第一性原理：架构分层与设计权衡

为了让最容易出隐蔽 Bug 的逻辑（文本解析、JSON-RPC 协议、退避状态机、UTF-8/UTF-16 日志裁剪）都能在无 Windows 环境下接受 ASan/UBSan 严格测试，项目按「纯算法内核」与「Win32 系统边界」严格分层：

| 层级 | 模块 | 职责与核心不变量 |
| :--- | :--- | :--- |
| **纯 C11 可移植内核**（零 Win32 依赖，100% 单元测试 + ASan/UBSan） | `conf_text` | 解析 `aria2.conf`、规范化 Windows 路径、O(N) 哈希清洗 BT Tracker、保留 BOM/换行符原子重写键值、JSON 转义 |
| | `rpc_proto` | 构造 JSON-RPC 2.0 请求体、校验 HTTP 状态行与 `Content-Length`（防整数溢出）、仅在 Body 校验 `"result"`/`"error"` |
| | `retry` | 指数退避 + 60 秒健康重置 + 5 次熔断锁状态机 |
| | `text_util` | 逻辑行号格式化、按宽字符边界裁剪日志（杜绝 `memchr` 误把中文低字节 `0x0A` 当换行）、UTF-8 尾部残缺字节对齐 |
| **Win32 边界层**（MinGW `-Werror` 交叉编译 + `cppcheck` 静态检查） | `main` / `tray` | 单实例互斥、隐藏消息窗口、Windows 关机时序编排、托盘状态缓存与菜单防重入 |
| | `aria2_proc` | Job Object 进程托管、EcoQoS 隔离、配置 mtime+size 缓存、Winsock 回环传输、日志轮转 |
| | `conf_watch` | `FindFirstChangeNotificationW` 事件驱动监听 + 250 ms 防抖（过滤 `aria2.log` 高频写入噪音） |
| | `tracker_updater` | 动态加载/卸载 `winhttp.dll`、多镜像回退拉取、临时文件 `FlushFileBuffers` + `MoveFileExW` 原子落盘 |
| | `log_viewer` | 增量 tail 引擎、NTFS 文件 ID 防隧道效应检测、系统主题与 DPI 自适应 |
| | `crash` / `shell_open` / `sys_dll` / `win_io` | 崩溃现场无 CRT 写 minidump、防引号注入打开目录、防 DLL 劫持仅从 System32 加载系统库、公共文件 I/O 封装 |

### 常见问题（FAQ）

- **改完 `aria2.conf` 后为什么下载目录或线程数没立刻变？**
  `aria2c` 只在启动那一刻读取配置文件，运行中不会自动重读（只有 `bt-tracker` 支持通过 RPC 热更新）。当你保存 `aria2.conf` 后，托盘悬停和菜单会自动把「重启 Aria2」标为「重启 Aria2（应用新配置）」，点一下即可生效。
- **为什么托盘提示「未启用 RPC」或「rpc-secure 启用，无法管理」？**
  管理器需要通过 `http://127.0.0.1:<port>/jsonrpc` 通知 `aria2c` 保存会话和热更新 Tracker。如果配置文件里没有 `enable-rpc=true`，或者开启了 `rpc-secure=true`（HTTPS），管理器就无法连接本机 RPC，退出时只能退化为直接结束进程。建议参考 `aria2.conf.example` 保持 `enable-rpc=true` 与 `rpc-listen-all=false`。
- **点击「更新 BT Tracker」失败怎么办？**
  程序已内置 3 个镜像源自动回退。如果全部失败，请检查本机网络/代理设置，并确认程序所在目录对 `aria2.conf` 有写入权限（切勿放在需要管理员权限的 `C:\Program Files\` 下直接运行）。
- **程序产生的所有文件有哪些？会污染系统盘吗？**
  不会。程序只在自己所在目录产生 `aria2.log`、`aria2.log.1`（轮转备份）、`aria2.session`，以及仅在真正崩溃时才会创建的 `crashdumps\`。

## English

**Aria2Manager** is an **ultra-lightweight, native C11 (Win32 API) background manager for Aria2 on Windows**, redesigned from first principles based on [alexhua/Aria2-Manager](https://github.com/alexhua/Aria2-Manager) and [phuslu/taskbar](https://github.com/phuslu/taskbar). It is a single portable executable: it only reads and writes inside its own folder, touching the `HKCU` registry solely when the user explicitly opts in to "Start with Windows".

### Key Features

- **Silent Supervision & Clean Shutdown**: Launches `aria2c.exe` with `CREATE_NO_WINDOW` (zero `conhost.exe`), auto-creates a missing `input-file` session file and `save-session` parent directory, binds `aria2c` to a Win32 Job Object (`KILL_ON_JOB_CLOSE`) to prevent orphan processes, and retries crashes with exponential backoff (1s → 2s → 4s → 8s → 16s, capped at 30s, circuit-breaking after 5 failures with explicit tray status—and immediately re-arming when `aria2.conf` is edited). Supports manual **Start / Stop / Restart**, immediate missing-binary notice, and single-instance wake notification on double launch. On exit or Windows logoff, flushes `aria2.session` via loopback JSON-RPC within Windows' 5-second `HungAppTimeout` budget.
- **Explicit Degradation Visibility**: If `enable-rpc` is off or `rpc-secure=true` is enabled (the manager only speaks plaintext loopback HTTP), startup balloons, tray tooltips, and the tray status row surface the exact limitation instead of silently falling back to a hard kill.
- **Minimal Footprint & EcoQoS**: Pure C11 + Win32 API with zero third-party dependencies, Windows 10/11 EcoQoS Efficiency Mode (explicitly cleared on child `aria2c.exe`), `LR_SHARED` icon handles, on-demand `winhttp.dll` load/unload, MSVC `/DELAYLOAD:ws2_32.dll`, and automatic idle working-set trimming (~0.5–1.5 MB idle RAM, 0% idle CPU).
- **Instant `aria2.log` Viewer**: Double-click the tray icon to toggle in milliseconds. Follows Windows light/dark themes and Per-Monitor V2 DPI, tails 64 KB increments every second with inline logical line numbers (`[0001]`), trims oldest whole lines to always keep the newest output, and supports **`Ctrl+A`** (select all), **`F5`** (refresh now), **`Esc`** (close & free memory), clear, copy-all, and jump-to-latest.
- **Multi-Mirror One-Click BT Tracker Update**: Asynchronously fetches from 3 HTTPS mirrors with automatic fallback (`cf.trackerslist.com` → `fastly.jsdelivr.net` → `raw.githubusercontent.com`), validates strict BT schemes (`http`/`https`/`udp`/`ws`/`wss`) inside the fallback loop to skip HTTP 200 HTML challenge pages, deduplicates in O(N) time, atomically updates `bt-tracker=` in `aria2.conf`, and hot-applies via loopback JSON-RPC.
- **Event-Driven Config Watch & Diagnostics**: Uses `FindFirstChangeNotificationW` with 250 ms debounce (zero polling) to detect `aria2.conf` edits, rotates `aria2.log` to `aria2.log.1` past 8 MB before launch, and lazily writes minidumps to `crashdumps\` (last 2 kept) only if a crash actually occurs.

## 构建、测试与发布 / Build, Test & Release

- **Windows 编译 / Build**：
  - MSVC x64（推荐）：运行 `build_msvc.bat`（或 `cmake -B build -A x64 -DAPP_VERSION=1.0.0 && cmake --build build --config Release`）
  - MinGW-w64：运行 `build_mingw.bat`
  - 两个 `.bat` 仅为 CMake 薄封装，所有编译与链接参数统一维护在 `CMakeLists.txt`。
- **可移植单元测试 / Portable Unit Tests（Linux / macOS / Windows 均可运行）**：
  ```bash
  cmake -B build-tests -DCMAKE_BUILD_TYPE=Debug
  cmake --build build-tests
  ctest --test-dir build-tests --output-on-failure
  ```
  覆盖 4 个零 Win32 依赖的核心模块：`conf_text`（配置解析与 Tracker 清洗）、`rpc_proto`（JSON-RPC 报文构造与 HTTP 响应校验）、`retry`（退避与熔断状态机）、`text_util`（宽字符整行裁剪与 UTF-8 尾部对齐）。
- **持续集成 / CI**：
  - `unit-test`：在 Linux 上运行普通 Debug 测试 + **ASan / UBSan / LSan** 内存与未定义行为检查。
  - `cross-compile`：使用 MinGW-w64 以 `-Wall -Wextra -Werror` 交叉编译完整 Windows 可执行文件。
  - `static-analysis`：使用 `cppcheck --enable=warning,performance,portability --error-exitcode=1` 扫描 `src/`。
  - `build-and-release`：前三道闸门全部通过后在 `windows-latest` 构建 MSVC x64 产物并生成 `SHA256SUMS.txt`；Release 说明自动截取本文件「中文介绍」一节。

## 许可证 / License

[MIT](LICENSE)
