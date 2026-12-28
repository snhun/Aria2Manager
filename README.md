# Aria2Manager

## 中文介绍

**Aria2Manager 是给 `aria2c.exe` 配的一个安静管家**：纯 C11 + Win32 API 写的单文件绿色程序，无第三方运行时依赖，平时缩在系统托盘里。

### 为什么需要它？

`aria2c` 只是一个下载引擎，单独用有三个麻烦：会挂一个命令行黑框、强杀会丢未保存的下载进度、崩溃或配置出错时要人工盯着。Aria2Manager 只解决这几件事：

- **不弹黑框、不留孤儿进程**：用 `CREATE_NO_WINDOW` 隐藏启动 `aria2c`，并把它放进 Win32 Job Object——即使管理器被强杀，系统也会一并结束 `aria2c`。
- **退出先存进度**：点「退出」或 Windows 关机时，先通过本机 `127.0.0.1` JSON-RPC 显式调用 `aria2.saveSession` 与 `aria2.shutdown` 让 `aria2c` 把进度写入 `aria2.session`（即使配置中未写 `save-session` 也会默认托管到同目录 `aria2.session`），超时再强杀，整体控制在 Windows 5 秒关机时限内。
- **崩了会重试，错了会明说**：进程退出按 1s→2s→4s→8s 指数退避重试，第 5 次连续失败立即暂停并显示在托盘；保存 `aria2.conf` 会自动解除暂停并重试。若未开启 RPC、开了 `rpc-secure=true` 或 Job Object 托管降级，托盘会直接提示降级原因，不偷偷退化为强杀。
- **常驻几乎无感**：支持时启用 EcoQoS，按需加载并卸载 `winhttp.dll`，空闲自动归还工作集（约 0.5–1.5 MB 内存、0% CPU）。除用户主动勾选「开机自启动」写 `HKCU` 外，只读写程序所在目录。

### 30 秒上手

1. 在一个普通文件夹（不要放需要管理员权限的 `C:\Program Files\`）放入三个文件：
   - `Aria2Manager.exe`
   - `aria2c.exe`（从 [aria2 官方 Releases](https://github.com/aria2/aria2/releases) 下载 Windows x64 版本，推荐 1.36+）
   - `aria2.conf`：复制压缩包或仓库里的 [`aria2.conf.example`](aria2.conf.example) 改名，按需修改 `dir=` 下载目录
2. 双击 `Aria2Manager.exe`，托盘出现图标即已托管运行（重复双击只会唤醒已有实例）。
3. 托盘操作：
   - **双击图标**：打开/关闭实时日志（支持 `Ctrl+A` 全选、`F5` 刷新、`Esc` 关闭）。
   - **右键菜单**：启动/停止/重启 Aria2、打开下载目录、编辑配置（直接调用系统记事本打开文本文件，不依赖外部扩展名关联）、一键更新 BT Tracker（3 个 HTTPS 镜像自动回退、校验去重、RPC 热生效）、清空日志、开关开机自启动。

### 用起来要知道的两件事

- **改配置为什么要点「应用新配置」？** `aria2c` 只在启动时读配置（Tracker 除外，可走 RPC 热更新）。监听目录发现 `aria2.conf` 改动后，托盘会提示「重启 Aria2（应用新配置）」。
- **为什么要保持 `enable-rpc=true` 和 `rpc-secure=false`？** 管理器只连本机明文回环 HTTP（`http://127.0.0.1:<port>/jsonrpc`）来做优雅退出和 Tracker 热更新；关掉 RPC 或开启 HTTPS（`rpc-secure=true`）后，这两件事都做不到，退出只能直接结束进程。

日志超过 8 MB 会在下次启动前轮转为 `aria2.log.1`；只有真的发生未捕获崩溃时才会生成 `crashdumps\`（保留最近 2 份 minidump）。

### 代码怎么分层？

把「算文本/协议的纯逻辑」和「调 Windows 的代码」分开，核心逻辑不用 Windows 也能跑测试：

| 层 | 模块 | 做什么 |
| :--- | :--- | :--- |
| 纯 C11 内核（无 Win32 依赖，单测 + ASan/UBSan） | `conf_text`、`rpc_proto`、`retry`、`text_util` | 配置解析与 Tracker 去重清洗、JSON-RPC/HTTP 报文校验、退避熔断状态机、UTF-8 整行裁剪与对齐 |
| Win32 边界层（MinGW `-Werror` + `cppcheck`） | `main`/`tray`、`aria2_proc`、`conf_watch`、`tracker_updater`、`log_viewer` 等 | 托盘与关机时序、Job Object 托管、250 ms 防抖配置监听、多镜像拉取原子写盘、增量日志查看、崩溃 minidump 与防 DLL 劫持 |

灵感与重构基础：[alexhua/Aria2-Manager](https://github.com/alexhua/Aria2-Manager)、[phuslu/taskbar](https://github.com/phuslu/taskbar)。

## English

**Aria2Manager is a tiny native C11 (Win32) tray supervisor for `aria2c.exe` on Windows**—one portable EXE, zero third-party runtime dependencies. Put `Aria2Manager.exe`, `aria2c.exe`, and `aria2.conf` (copy [`aria2.conf.example`](aria2.conf.example)) in the same writable folder and run it.

- **Silent, leak-free supervision**: launches `aria2c` with `CREATE_NO_WINDOW` inside a Win32 Job Object (`KILL_ON_JOB_CLOSE`), with exponential backoff retries (1s→2s→4s→8s, pausing on the 5th consecutive failure) and single-instance wake-up (standard `MAX_PATH` paths supported).
- **Clean shutdown**: asks `aria2c` over loopback JSON-RPC (`aria2.saveSession` + `aria2.shutdown`) to flush `aria2.session` on exit or Windows shutdown (defaulting session persistence to `<dir>/aria2.session` when omitted) before falling back to a kill, within the 5-second shutdown budget. If `enable-rpc` is off, `rpc-secure=true`, or Job Object attachment degrades, the tray shows the degraded state explicitly.
- **Lightweight & portable**: ~0.5–1.5 MB idle RAM, EcoQoS where supported, on-demand `winhttp.dll`, and writes only inside its own folder except `HKCU` when you opt into Start with Windows.
- **Tray tools**: double-click for a live log viewer (`Ctrl+A`, `F5`, `Esc`); right-click for start/stop/restart, config editing (auto-detected edits prompt to apply), one-click multi-mirror BT Tracker update with RPC hot-apply, log rotation at 8 MB, and crash-only minidumps (`crashdumps\`, last 2 kept).

## 构建、测试与发布 / Build, Test & Release

- **Windows 构建**：MSVC x64 运行 `build_msvc.bat`，MinGW-w64 运行 `build_mingw.bat`（均为 CMake 封装，参数统一在 `CMakeLists.txt`）。
- **跨平台单元测试**（Linux / macOS / Windows，覆盖上述 4 个纯 C 模块）：

  ```bash
  cmake -B build-tests -DCMAKE_BUILD_TYPE=Debug
  cmake --build build-tests
  ctest --test-dir build-tests --output-on-failure
  ```

- **CI**：依次跑 Linux Debug + ASan/UBSan/LSan 单测、MinGW `-Wall -Wextra -Werror` 交叉编译、`cppcheck` 静态检查，全过后在 Windows 构建 MSVC 产物和 `SHA256SUMS.txt`；Release 说明自动取上方「中文介绍」一节。

## 许可证 / License

[MIT](LICENSE)
