# Aria2Manager / Aria2 管理器

## 中文介绍

**Aria2Manager** 是一款基于 [alexhua/Aria2-Manager](https://github.com/alexhua/Aria2-Manager) 与 [phuslu/taskbar](https://github.com/phuslu/taskbar) 重构的 **Windows 超轻量高性能纯 C (Win32 API) Aria2 后台管理器**。单文件、绿色免安装：只读写自己所在的目录，除用户主动勾选「开机自启动」外不写注册表。

### 核心特性

- **开箱即用与自动清理**：启动自动加载同目录 `aria2.conf`（自动补建缺失的 `input-file` 会话文件）并以无控制台模式运行 `aria2c.exe`；启动失败会自动退避重试而不是一直静默；退出时先通过本机 JSON-RPC 优雅刷盘 `aria2.session`，再结合 Win32 Job Object 确保无残留进程；若 `enable-rpc` 未开或启用了 `rpc-secure`（管理器只走明文回环 HTTP），这两种降级都会在启动时与托盘状态里明确提示，而不是静默退化为强杀。
- **极致性能与低占用**：纯 C11 + Win32 API（零第三方依赖），启用 Windows 10/11 EcoQoS 效率模式与共享图标句柄，`winhttp.dll` 按需动态加载并即时卸载，MSVC 延迟加载 `ws2_32.dll`，常驻内存约 0.5–1.5 MB、空闲 CPU 0%。
- **极速日志查看器 (`aria2.log`)**：双击托盘图标或点击菜单秒开/秒关（不重启 Aria2、无 `conhost.exe`），浅色/深色主题自动跟随系统，状态条实时显示文件大小、行数与「跟随/已暂停」，默认自动换行并内嵌零开销逻辑行号 `[0001]`；每 1 秒做一次元数据预检并增量读取末尾 64 KB，跟随状态下只重绘新增行；窗口文本超过阈值时按整行丢弃最旧的日志、始终优先保留刚写入的行，并把显示量限制在编辑控件上限之内（不会因为装饰行号把新行挤掉），关闭即释放内存，支持一键清空、复制全部与跳到最新；同一会话内再次打开会沿用上次的窗口位置与大小（不落盘，保持绿色）。
- **一键更新 BT Tracker**：托盘右键手动从 [cf.trackerslist.com/all_aria2.txt](https://cf.trackerslist.com/all_aria2.txt) 异步拉取最新列表，原子写入 `aria2.conf` 的 `bt-tracker=` 字段并通过本机 JSON-RPC 立即热生效（会拒绝在缺少 `aria2.conf` 时凭空新建配置）。
- **可诊断、可热更新**：崩溃时自动写入 minidump 到程序目录下的 `crashdumps\`（保留最近 2 份，启动时提示；该目录**只在真正崩溃时创建**，平时不存在，也不会写到系统盘任何位置）；以文件系统变更通知（事件驱动、非轮询）监听同目录，`aria2.conf` 改动后立即刷新缓存、无需重启管理器（aria2 本身只在启动时读配置，需要它重新加载时托盘菜单会把「重启 Aria2」标成「应用新配置」）；`aria2.log` 超过 8 MB 时在下次启动前轮转为 `aria2.log.1`。
- **全中文托盘**：提供运行/停止双状态托盘图标与中文菜单（含版本号），支持开机自启动、打开下载目录、打开程序目录与编辑配置。

## English

**Aria2Manager** is an **ultra-lightweight, high-performance native C (Win32 API) background manager for Aria2 on Windows**, redesigned from [alexhua/Aria2-Manager](https://github.com/alexhua/Aria2-Manager) and [phuslu/taskbar](https://github.com/phuslu/taskbar). One file, no installer: it only reads and writes its own folder, and touches the registry only when the user explicitly enables "Start with Windows".

### Key Features

- **Automatic Startup & Clean Shutdown**: Launches `aria2c.exe` silently (`CREATE_NO_WINDOW`, zero `conhost.exe`) using the same-directory `aria2.conf` (auto-creating a missing `input-file` session file). A failed start is retried with backoff instead of failing silently. On exit, flushes `aria2.session` gracefully via local JSON-RPC and guarantees zero orphan processes via Win32 Job Objects. If `enable-rpc` is off, or `rpc-secure` is on (the manager only speaks plain loopback HTTP), both degradations are surfaced at start-up and in the tray status instead of silently falling back to a hard kill.
- **Minimal Footprint & EcoQoS**: Pure C11 + Win32 API with zero third-party dependencies, Windows 10/11 EcoQoS Efficiency Mode, `LR_SHARED` icon handles, on-demand `winhttp.dll` load/unload, and MSVC `/DELAYLOAD` for `ws2_32.dll` (~0.5–1.5 MB idle working set, 0% idle CPU).
- **Instant `aria2.log` Viewer**: Double-click the tray icon to open/close in milliseconds without restarting Aria2. A light/dark palette follows the system theme, a status strip shows file size, line count and the live follow/paused state, and the view keeps zero-overhead inline logical line numbers (`[0001]`) with word wrap. A 1-second metadata pre-check tails 64 KB increments, repainting only the new lines while following; once the text passes the trim threshold it drops the oldest whole lines first and keeps the lines that just arrived, bounded by the edit control's own limit so decoration can never push new lines out. Memory is reclaimed immediately on close, with one-click clear, copy-all and jump-to-latest; reopening within the same session reuses the previous window geometry (memory only, nothing written to disk).
- **One-Click BT Tracker Update**: Asynchronously fetches [cf.trackerslist.com/all_aria2.txt](https://cf.trackerslist.com/all_aria2.txt) via WinHTTP, atomically updates `bt-tracker=` in `aria2.conf`, and hot-applies it live via local JSON-RPC (refuses to create a config file from scratch when `aria2.conf` is missing).
- **Diagnosable & Hot-Reloadable**: unhandled crashes write a minidump into `crashdumps\` next to the executable (last 2 kept, surfaced on next start; the folder is **only created when a crash actually happens**, never outside the program folder); the app folder is watched through file-system change notifications (event driven, no polling) so edits to `aria2.conf` refresh the cached settings without restarting the manager (aria2 itself only reads the file at start-up, so the tray menu relabels "Restart Aria2" to "apply new config" whenever a restart is what you need); `aria2.log` is rotated to `aria2.log.1` before the next start once it passes 8 MB.
- **Tray Controls**: Dual running/stopped icons, Chinese tray menu with the build version, boot auto-start (`HKCU`, opt-in), plus shortcuts to the download folder, the program folder and the config file.

## 构建与使用 / Build & Usage

- **编译 / Build**：`build_msvc.bat`（推荐）、`build_mingw.bat`，或 `cmake -B build -A x64 -DAPP_VERSION=1.0.0 && cmake --build build --config Release`。两个 `.bat` 只是 CMake 的薄封装，编译与链接参数只维护在 `CMakeLists.txt`。
- **测试 / Tests**：`cmake -B build-tests && cmake --build build-tests && ctest --test-dir build-tests --output-on-failure`（可移植，Linux/CI 无需 Windows 目标也能跑）。覆盖 `conf_text`（`aria2.conf` 解析 / Tracker 清洗）、`retry`（重启退避策略）与 `text_util`（日志行号前缀、按预算裁剪整行、UTF-8 尾部对齐）。配置解析整体是纯文本、无 Win32 依赖的：它只把文件解码成字段，把「相对路径怎么落到盘上」留给 `aria2_proc.c`，因此解析逻辑（含长行、BOM、超长值、重复键这些真实配置里会遇到的形状）能在无 Windows 的环境里被直接测到；`retry` 与 `text_util` 同理，从 Win32 代码里抽出来正是为了可测——日志裁剪里那处「按字节找换行」的缺陷就是被这样一套（含中日韩字符的）用例钉住的。
- **持续集成 / CI**：`unit-test` 在 Linux 上跑 CTest；同一份测试再用 ASan + UBSan 跑一遍（配置解析曾有一处 `realloc` 后的重复释放，只有内存检查器能发现）；`cross-compile` 用 MinGW-w64 以 `-Werror` 交叉编译 Windows 目标，让纯 Win32 的那些文件在 Linux 上就暴露编译问题，而不是等到 `windows-latest` 才发现。
- **发布 / Release**：在 Actions 页面手动触发工作流，版本号默认 `1.0.0`；发布说明默认取本文件「中文介绍」一节，可在触发时追加补充说明。
- **使用 / Usage**：把 `Aria2Manager.exe` 放进 `aria2c.exe` 同目录，配置命名为 `aria2.conf`（见 `aria2.conf.example`），双击启动。程序只在该目录内产生 `aria2.log`、`aria2.session`、`aria2.log.1`，崩溃时另有 `crashdumps\`。

## 许可证 / License

[MIT](LICENSE)
