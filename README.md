# Aria2Manager / Aria2 管理器

## 中文介绍

**Aria2Manager** 是一款基于 [alexhua/Aria2-Manager](https://github.com/alexhua/Aria2-Manager) 与 [phuslu/taskbar](https://github.com/phuslu/taskbar) 重构的 **Windows 超轻量高性能纯 C (Win32 API) Aria2 后台管理器**，完全兼容 [Aria2 Explorer](https://chromewebstore.google.com/detail/aria2-explorer/mpkodccbngfoacfalldjimigbofkhgjn) 的 `aria2://` 协议。

### 核心特性
- **开箱即用与自动清理**：启动自动加载同目录 `aria2.conf`（自动补建缺失的 `input-file` 会话文件）并以无控制台模式运行 `aria2c.exe`；退出时先通过本机 JSON-RPC 优雅刷盘 `aria2.session`，再结合 Win32 Job Object 确保无残留进程。
- **极致性能与低占用**：纯 C11 + Win32 API（零第三方依赖），启用 Windows 10/11 EcoQoS 效率模式与共享图标句柄，`winhttp.dll` 按需动态加载并即时卸载，MSVC 延迟加载 `ws2_32.dll` / `ole32.dll`，常驻内存约 0.5–1.5 MB、空闲 CPU 0%。
- **极速日志查看器 (`aria2.log`)**：双击托盘图标或点击菜单秒开/秒关（不重启 Aria2、无 `conhost.exe`），浅色/深色主题自动跟随系统，状态条实时显示文件大小、行数与「跟随/已暂停」，默认自动换行并内嵌零开销逻辑行号 `[0001]`；每 1 秒做一次元数据预检并增量读取末尾 64 KB，跟随状态下只重绘新增行，关闭即释放内存，支持一键清空、复制全部与跳到最新。
- **一键更新 BT Tracker**：托盘右键手动从 [cf.trackerslist.com/all_aria2.txt](https://cf.trackerslist.com/all_aria2.txt) 异步拉取最新列表，原子写入 `aria2.conf` 的 `bt-tracker=` 字段并通过本机 JSON-RPC 立即热生效（会拒绝在缺少 `aria2.conf` 时凭空新建配置）。
- **可诊断、可热更新**：崩溃时自动写入 minidump 到 `%LOCALAPPDATA%\Aria2Manager`（保留最近 3 份，启动时提示）；以文件系统变更通知（事件驱动、非轮询）监听同目录，`aria2.conf` 改动后立即刷新缓存、无需重启管理器；`aria2.log` 超过 8 MB 时在下次启动前轮转为 `aria2.log.1`。
- **全中文托盘与免管理员注册**：提供运行/停止双状态文件与托盘图标，支持开机自启动、打开下载目录、编辑配置及免管理员权限注册 `aria2://` 协议。

### 编译与使用
- **本地编译**：运行 `build_msvc.bat`（推荐）、`build_mingw.bat`，或直接用 CMake：`cmake -B build -A x64 -DAPP_VERSION=1.0.0 && cmake --build build --config Release`。两个 .bat 只是 CMake 的薄封装，编译参数只维护在 `CMakeLists.txt` 一处。
- **正式发布**：在 GitHub Actions 页面手动触发工作流，默认版本号 `1.0.0` 并勾选发布 Release，即可自动编译并上传 `Aria2Manager.exe` 与 `SHA256SUMS.txt`。
- **运行方式**：将 `Aria2Manager.exe` 放入 `aria2c.exe` 同目录，将配置文件命名为 `aria2.conf`（可参考 `aria2.conf.example`），双击启动即可。

## English

**Aria2Manager** is an **ultra-lightweight, high-performance native C (Win32 API) background manager for Aria2 on Windows**, redesigned from [alexhua/Aria2-Manager](https://github.com/alexhua/Aria2-Manager) and [phuslu/taskbar](https://github.com/phuslu/taskbar) with full `aria2://` protocol compatibility for [Aria2 Explorer](https://chromewebstore.google.com/detail/aria2-explorer/mpkodccbngfoacfalldjimigbofkhgjn).

### Key Features
- **Automatic Startup & Clean Shutdown**: Launches `aria2c.exe` silently (`CREATE_NO_WINDOW`, zero `conhost.exe`) using the same-directory `aria2.conf` (auto-creating a missing `input-file` session file). On exit, flushes `aria2.session` gracefully via local JSON-RPC and guarantees zero orphan processes via Win32 Job Objects.
- **Minimal Footprint & EcoQoS**: Pure C11 + Win32 API with zero third-party dependencies, Windows 10/11 EcoQoS Efficiency Mode, `LR_SHARED` icon handles, on-demand `winhttp.dll` load/unload, and MSVC `/DELAYLOAD` for `ws2_32.dll` and `ole32.dll` (~0.5–1.5 MB idle working set, 0% idle CPU).
- **Instant `aria2.log` Viewer**: Double-click the tray icon to open/close in milliseconds without restarting Aria2. A light/dark palette follows the system theme, a status strip shows file size, line count and the live follow/paused state, and the view keeps zero-overhead inline logical line numbers (`[0001]`) with word wrap. A 1-second metadata pre-check tails 64 KB increments, repainting only the new lines while following, with immediate memory reclaim on close plus one-click clear, copy-all and jump-to-latest.
- **One-Click BT Tracker Update**: Asynchronously fetches [cf.trackerslist.com/all_aria2.txt](https://cf.trackerslist.com/all_aria2.txt) via WinHTTP, atomically updates `bt-tracker=` in `aria2.conf`, and hot-applies it live via local JSON-RPC (refuses to create a config file from scratch when `aria2.conf` is missing).
- **Diagnosable & Hot-Reloadable**: unhandled crashes write a minidump to `%LOCALAPPDATA%\Aria2Manager` (last 3 kept, surfaced on next start); the app folder is watched through file-system change notifications (event driven, no polling) so edits to `aria2.conf` refresh the cached settings without restarting the manager; `aria2.log` is rotated to `aria2.log.1` before the next start once it passes 8 MB.
- **Tray Controls & No-Admin Registration**: Dual running/stopped icons, Chinese tray menu, boot auto-start (`HKCU`), download folder shortcut, config editor, and per-user `aria2://` URL scheme registration without UAC elevation.

### Build & Usage
- **Local Build**: Run `build_msvc.bat` (recommended), `build_mingw.bat`, or call CMake directly: `cmake -B build -A x64 -DAPP_VERSION=1.0.0 && cmake --build build --config Release`. Both `.bat` files are thin CMake wrappers, so compile/link flags live in `CMakeLists.txt` only.
- **Tests**: `cmake -B build-tests && cmake --build build-tests && ctest --test-dir build-tests --output-on-failure` (portable — it also builds on Linux/CI without the Windows target).
- **GitHub Release**: Trigger the workflow manually in GitHub Actions (default version `1.0.0`, Release publishing enabled by default) to build and publish `Aria2Manager.exe` and `SHA256SUMS.txt`.
- **Usage**: Place `Aria2Manager.exe` alongside `aria2c.exe` and `aria2.conf` (see `aria2.conf.example`), then launch `Aria2Manager.exe`.
