# Aria2Manager

## 中文介绍

**Aria2Manager 是给 `aria2c.exe` 配的一个安静管家**：纯 C11 + Win32 API 写的单文件绿色程序，无第三方运行时依赖，平时缩在系统托盘里。

### 为什么需要它？

`aria2c` 只是一个下载引擎，单独用有三个麻烦：会挂一个命令行黑框、强杀会丢未保存的下载进度、崩溃或配置出错时要人工盯着。Aria2Manager 只解决这几件事：

- **不弹黑框、不留孤儿进程**：用 `CREATE_NO_WINDOW` 隐藏启动 `aria2c`，并把它放进 Win32 Job Object——即使管理器被强杀，系统也会一并结束 `aria2c`。
- **退出先存进度**：点「退出」或 Windows 关机时，先通过本机 `127.0.0.1` JSON-RPC 调 `aria2.saveSession` 刷盘会话、再发 `aria2.shutdown`，超时兜底强杀。上游 aria2 的 `shutdown` 本身是延迟约 3 秒的 `TimedHaltCommand`，因此管理器不再干等 1s+0.4s 后强杀，而是用同一个 2600 ms 严格单调 deadline 分配预算：`saveSession` 单次上限 1800 ms（关机路径慢落盘约有 1.6–1.8s 窗口），`shutdown` RPC 上限 300 ms、发后短等上限 200 ms，最后强杀兜底（终止后等待 ≤250 ms，同样受剩余 deadline 截断），退出序列各阶段等待总预算严格受 **2600 ms** deadline 约束，为 Windows 5 秒关机时限留出充足余量（手动停止/重启总预算更紧，为 1450 ms）。会话默认写入程序目录下的 `aria2.session`：`input-file` 与 `save-session` 都省略时自动补齐该默认闭环；只写自定义 `input-file` 而省略 `save-session` 时不注入自动保存（不覆写你的清单，也不另存下次不读的 session）；显式 `save-session=` 空值则主动关闭自动保存（未启用保存时退出跳过 `saveSession`，详见配置模板注释）。只要 `enable-rpc=true`、`rpc-secure=false` 且 `rpc-secret` 未超长（≤255 字节；未填 secret 时走自动生成的 32 hex 随机密钥或无密钥空 token，均可走 RPC），就会尝试 RPC 停机；RPC 关闭、`rpc-secure=true` 或密钥 ≥256B 超长时跳过 RPC，直接走有界终止兜底。
- **崩了会重试，错了会明说**：进程退出按 1s→2s→4s→8s 指数退避重试，第 5 次连续失败立即暂停并显示在托盘；保存 `aria2.conf` 会自动解除暂停并重试。若未开启 RPC、开了 `rpc-secure=true`、密钥超长或 Job Object 托管降级，托盘会直接提示降级原因，不偷偷退化为强杀。
- **常驻几乎无感、边界诚实**：支持时启用 EcoQoS，按需加载并卸载 `winhttp.dll`，空闲自动归还工作集（约 0.5–1.5 MB 内存、0% CPU）。管理器自身的日志/会话/临时文件/崩溃转储默认留在程序所在目录，**下载文件写入你在 `dir=` 指定的目录**（模板默认 `./downloads`，即程序目录下的 `downloads`）。若你自行把 `log`/`save-session`/`input-file` 配到外部路径，管理器也会按该配置在那些路径建目录/写文件；但在网络 UNC 路径上管理器不会预建目录或预创建 session 文件（避免断网卡 UI），交给 `aria2c` 自己处理。除主动勾选「开机自启动」写 `HKCU` Run 外不改注册表（读取系统主题只是读操作）。

### 30 秒上手

1. 在一个普通文件夹（不要放需要管理员权限的 `C:\Program Files\`）放入三个文件：
   - `Aria2Manager.exe`
   - `aria2c.exe`（从 [aria2 官方 Releases](https://github.com/aria2/aria2/releases) 下载 Windows x64 版本，推荐 1.36+）
   - `aria2.conf`：复制 [`aria2.conf.example`](aria2.conf.example) 改名为 `aria2.conf` 即可直接运行（默认下载到程序目录下的 `./downloads`，无需改配置也能开箱使用；想存到其它盘再改 `dir=`，例如 `D:/Downloads`）。配置文件请保存为 UTF-8 或 ANSI 文本。
2. 双击 `Aria2Manager.exe`，托盘出现图标即已托管运行（单实例为全局固定互斥：同机不同目录的第二份实例会唤醒已有窗口后退出，重复双击也只会唤醒已有实例）。
3. 托盘操作：
   - **双击图标**：打开/关闭实时日志（支持 `Ctrl+A` 全选、`F5` 刷新、`Esc` 关闭）。
   - **右键菜单**：启动/停止/重启 Aria2、打开下载目录、编辑配置（直接调用系统记事本打开文本文件，不依赖外部扩展名关联）、一键更新 BT Tracker（3 个 HTTPS 镜像自动回退、校验去重、RPC 热生效；若 `aria2.conf` 是 PowerShell `Out-File` 默认产生的 UTF-16 编码或含 NUL 字节，会**拒绝改写并提示另存为 UTF-8/ANSI 文本**，以保护原配置不被截断）、清空日志、开关开机自启动。

### 用起来要知道的几件事

- **改配置为什么要点「应用新配置」？** `aria2c` 只在启动时读配置（Tracker 除外，可走 RPC 热更新）。监听目录发现 `aria2.conf` 改动后，托盘会提示「重启 Aria2（应用新配置）」。管理器用于 RPC/日志/会话与命令行托管的 `running_*` 快照以**每次启动时强制读取的磁盘 `aria2.conf`** 为准（启动前强制重读，不用旧缓存覆盖新配置）。监听按内容哈希识别变更（FAT32 粗时间戳下同尺寸改动也不漏报）；遇内核缓冲溢出（1022）会补偿重读，遇 I/O 错误、移动盘拔插或 SMB 瞬断自动转入 3 秒降级轮询并自愈恢复事件驱动监听。
- **配置过大怎么办？** 管理器解析上限为 512 KB；若 `aria2.conf` 超过 512 KB，为避免伪造 RPC 状态误杀进程，管理器会**拒绝托管启动**并提示精简配置（`aria2c` 本身没有此限制）。
- **为什么要保持 `enable-rpc=true` 和 `rpc-secure=false`？** 管理器只连本机明文回环 HTTP（`http://127.0.0.1:<port>/jsonrpc`）来做优雅退出和 Tracker 热更新；关掉 RPC 或开启 HTTPS（`rpc-secure=true`）后，这两件事都做不到，退出只能直接结束进程。

日志超过 8 MB 会在下次启动前轮转为 `aria2.log.1`（日志路径为目录如 `log=.` 时管理器不启用日志查看入口）；只有真的发生未捕获崩溃时才会生成 `crashdumps\`（保留最近 2 份 minidump）。

### RPC 安全：CORS 不是鉴权

- **关闭 CORS 挡不住网页盲发**：`rpc-allow-origin-all=false` 只是不让网页 JS 读取跨源响应，**不能**阻止恶意网页用 `text/plain` 简单请求向 `127.0.0.1:6800/jsonrpc` 盲发 JSON-RPC 命令（CSRF）。真正可靠的防护是 `rpc-secret` 令牌，配合默认 `rpc-listen-all=false` 只监听本机回环。
- **默认本机已自动防盲发**：当 `enable-rpc=true`、`rpc-secure=false`、`rpc-allow-origin-all=false` 且未填 `rpc-secret` 时，管理器每次启动自动生成一个 32 位小写十六进制随机 `rpc-secret` 传给 `aria2c`，自身的 `saveSession`/`shutdown`/Tracker 热更新自动携带它。随机 token 不写入配置文件，所以本机网页盲发伪造请求无法通过认证；代价是外部网页前端（AriaNg 等）不知道它、无法直接连。若不开跨源（`rpc-allow-origin-all=false`）却要接**非浏览器/特殊网络配置的外部 Web UI 或独立 RPC 客户端**，它们同样拿不到临时密钥，应在 `aria2.conf` 显式配置自定义 `rpc-secret`（显式密钥管理器绝不覆盖）。
- **何时必须自定义密钥**：要让 AriaNg 连接、或把 `rpc-allow-origin-all` 改为 `true` 时，必须在配置里设置强随机自定义 `rpc-secret` 并在 AriaNg 填同一 token（开启跨源后强烈建议必须设密钥；自定义后管理器原样使用、不再用随机密钥覆盖）。密钥建议 **1–255 字节**：管理器缓冲上限 255 字节，超长会标记 `rpc_secret_overflow` 并拒绝把空密钥误当无密钥发请求，导致无法 RPC 优雅刷盘。

### 代码怎么分层？

把「算文本/协议的纯逻辑」和「调 Windows 的代码」分开，核心逻辑不用 Windows 也能跑测试：

| 层 | 模块 | 做什么 |
| :--- | :--- | :--- |
| 纯 C11 内核（无 Win32 依赖，单测 + ASan/UBSan） | `conf_text`、`rpc_proto`、`retry`、`text_util` | 配置解析与 Tracker 去重清洗、JSON-RPC/HTTP 报文校验、退避熔断状态机、UTF-8 整行裁剪与对齐 |
| Win32 边界层（MinGW `-Werror` + MSVC `/W4 /WX` + `cppcheck`） | `main`/`tray`、`aria2_proc`、`conf_watch`、`tracker_updater`、`log_viewer` 等 | 托盘与关机时序、Job Object 托管、防抖配置监听与出错自愈降级重连、多镜像拉取原子写盘与编码保护、增量日志查看、崩溃 minidump 与防 DLL 劫持；非 Windows CI 另用 `tests/test_proc_mock.c` 模拟 Win32/Winsock 回归验证停机时序与配置快照 |

灵感与重构基础：[alexhua/Aria2-Manager](https://github.com/alexhua/Aria2-Manager)、[phuslu/taskbar](https://github.com/phuslu/taskbar)。

## English

**Aria2Manager is a tiny native C11 (Win32) tray supervisor for `aria2c.exe` on Windows**—one portable EXE, zero third-party runtime dependencies. Put `Aria2Manager.exe`, `aria2c.exe`, and `aria2.conf` (copy [`aria2.conf.example`](aria2.conf.example) and rename to `aria2.conf`, saved as UTF-8 or ANSI) in the same writable folder and run it. The template downloads straight into `./downloads` next to the EXE, so no edit is needed to start—even on a PC with no `D:` drive.

- **Silent, leak-free supervision**: launches `aria2c` with `CREATE_NO_WINDOW` inside a Win32 Job Object (`KILL_ON_JOB_CLOSE`), with exponential backoff retries (1s→2s→4s→8s, pausing on the 5th consecutive failure) and global single-instance wake-up (standard `MAX_PATH` paths supported; a second copy in another folder wakes the first and exits).
- **Clean shutdown with honest budget**: calls `aria2.saveSession` and then `aria2.shutdown` over loopback JSON-RPC before falling back to a kill. Upstream aria2's `shutdown` is a delayed `TimedHaltCommand` (~3s), so instead of pointlessly waiting 1s+0.4s and killing mid-flush, the supervisor allocates one strict 2600 ms monotonic deadline: `saveSession` timeout capped at 1800 ms (~1.6–1.8s window on the shutdown path for slow disks), `shutdown` RPC capped at 300 ms plus a ≤200 ms post-wait, then a kill fallback (post-terminate wait ≤250 ms, all clipped to the remaining deadline)—all exit-sequence waits strictly bounded by that **2600 ms** deadline, well inside Windows' 5-second shutdown limit (manual stop/restart uses a tighter 1450 ms budget). Session persistence defaults to `aria2.session` in the app folder when both `input-file` and `save-session` are omitted (closed loop auto-injected); with a custom `input-file` and omitted `save-session`, auto-save is left off so your URL list is never overwritten and no unread `aria2.session` is written; explicit `save-session=` disables auto-save (`saveSession` is skipped on stop when saving is off). This RPC path runs whenever `enable-rpc=true`, `rpc-secure=false`, and no `rpc-secret` overflow (≤255 bytes; with an omitted secret it uses the auto-generated 32-hex token or an empty no-secret token, both valid); with RPC disabled, `rpc-secure=true`, or an overlong secret (≥256 bytes), it skips RPC and goes straight to bounded process termination, reporting the degraded reason in the tray.
- **Lightweight, with explicit file boundaries**: ~0.5–1.5 MB idle RAM, EcoQoS where supported, on-demand `winhttp.dll`. The supervisor's own logs, session files, temp files, and crash dumps stay in its program folder by default; **downloaded files go to the `dir=` you configure** (template default `./downloads`). If you point `log`/`save-session`/`input-file` at external paths, the supervisor also creates directories and writes files at those configured paths—but on network UNC paths it skips pre-creating directories or session files to avoid UI hangs on network timeouts, leaving that to `aria2c`. It writes no registry keys except `HKCU` Run when you opt into Start with Windows (reading the system theme is read-only).
- **Tray tools**: double-click for a live log viewer (`Ctrl+A`, `F5`, `Esc`); right-click for start/stop/restart, config editing (auto-detected edits prompt to apply; `running_*` snapshots always come from a forced re-read of on-disk `aria2.conf` at startup; the watcher checks content hashes so same-size edits on FAT32 are never missed, and self-heals via 3s degraded polling back to event-driven watching on buffer overflow or SMB/removable-drive drops), one-click multi-mirror BT Tracker update with RPC hot-apply, log rotation at 8 MB, and crash-only minidumps (`crashdumps\`, last 2 kept). Tracker updates refuse to rewrite an `aria2.conf` encoded as UTF-16 (e.g. PowerShell `Out-File` default) or containing NUL bytes, prompting you to save as UTF-8/ANSI first so the file is never truncated. A config larger than 512 KB (the supervisor's parser limit) is refused for managed start rather than risking a kill based on a fake RPC state. A directory `log` path such as `log=.` disables the supervisor's log-viewer entry.

### RPC security: CORS is not authentication

- **CORS off ≠ CSRF protection**: `rpc-allow-origin-all=false` only stops web pages from reading cross-origin responses; it does not stop a malicious page from sending blind `text/plain` simple-request JSON-RPC POSTs to `127.0.0.1:6800/jsonrpc`. `rpc-secret` is the real protection, alongside `rpc-listen-all=false` (loopback only).
- **Protected by default on local loopback**: when `enable-rpc=true`, `rpc-secure=false`, `rpc-allow-origin-all=false`, and no `rpc-secret` is configured, the supervisor generates a fresh random 32-hex lowercase `rpc-secret` on every `aria2c` start and passes it via command line, using it automatically for its own `saveSession`/`shutdown`/Tracker RPC calls. The random token is not written to `aria2.conf`, so blind web forgeries fail—and external web UIs like AriaNg do not know it. If you keep cross-origin off (`rpc-allow-origin-all=false`) but use a non-browser or specially networked external Web UI / standalone RPC client, set an explicit `rpc-secret` in `aria2.conf`—those clients cannot learn the unwritten temporary token, and an explicit secret is never overwritten.
- **When you must set a custom secret**: to connect AriaNg or to enable `rpc-allow-origin-all=true` (cross-origin requests plus responses allowed—strongly recommended to set a secret first), set a strong random `rpc-secret` in `aria2.conf` and enter the same token in AriaNg. Custom secrets are used verbatim (never overwritten by the random one). Keep it **1–255 bytes**: 255 bytes is the supervisor's buffer limit; longer values trigger `rpc_secret_overflow` and are never treated as an empty/no-secret credential, which would otherwise break RPC graceful flush.

## 构建、测试与发布 / Build, Test & Release

- **Windows 构建**：MSVC x64 运行 `build_msvc.bat`，MinGW-w64 运行 `build_mingw.bat`（均为 CMake 封装，参数统一在 `CMakeLists.txt`）。脚本开头会预检 `cmake`；MinGW 脚本额外检查 `gcc` 与 `mingw32-make`（缺失时提示安装 MinGW-w64 并加入 `PATH`），MSVC 脚本失败时提示确认已安装 Visual Studio 2022/2026 C++ 工作负载（CMake VS 生成器不依赖 vcvars，但需已装 MSVC 编译器）。可传版本号参数如 `build_msvc.bat 1.1.3`（缺省 `1.1.3`，本地 CMake fallback 默认同为 `1.1.3`；CI/CMake 校验每段为 `0..65535` 且禁前导零）。成功后会把 exe 复制到当前目录（脚本会打印完整目标路径以便和 `aria2c.exe` 放一起测试，注意不要覆盖正在运行的实例），失败返回非零退出码。
- **跨平台单元测试**（覆盖 4 个纯 C 模块测试；Linux/macOS 为 5 组全跑，额外编译运行非 Windows 专属的 `tests/test_proc_mock.c` 模拟 Win32/Winsock 回归停机时序与配置快照，Windows MSVC 下按 `if(NOT WIN32)` 跳过该 mock 故为 4 组）：

  ```bash
  cmake -B build-tests -DCMAKE_BUILD_TYPE=Debug
  cmake --build build-tests
  ctest --test-dir build-tests --output-on-failure --no-tests=error
  ```

- **CI 与发布**（`.github/workflows/build.yml`）：
  - `push`（仅 `main` 分支）与 `pull_request` 自动跑测试；手动 `workflow_dispatch` 可测试并可选发布 Release。仅 `workflow_dispatch` 且 `publish_release=true` 时创建/更新 Release；非发布 dispatch 与 push/PR 也会构建并上传 workflow artifact，但不建/改 Release。Action 均固定 commit SHA；token 权限最小化——顶层 `permissions: contents: read`，仅 `build-and-release` job 静态声明 `contents: write`（fork PR token 只读，Release 变更另受发布条件门禁）。
  - 门禁依次包括：Linux Debug + ASan/UBSan/LSan 单测（含非 Windows `test_proc_mock` 停机时序与配置快照回归，`ctest` 加 `--no-tests=error` 防假绿）、MinGW `-Wall -Wextra -Werror` 交叉编译（版本与构建/发布输入一致，不硬编码另一版本）、`cppcheck`（含 `style`，`--error-exitcode=1`），全过后在 Windows 用 MSVC `/W4 /WX` 构建产物和 `SHA256SUMS.txt`。
  - 版本号规则：非 dispatch 事件固定用 CI 版本 `0.0.0`；dispatch 输入允许可选单个 `v` 前缀，主体必须是 ASCII `X.Y.Z`、每段 `0..65535` 且禁前导零（防 PE 16 位 `FILEVERSION` 回绕）。`inputs.version` 通过 `env: INPUT_VERSION` 传给 `prepare` job 的 **bash** 严格校验脚本（而非源码插值），校验后的版本经 `needs.prepare.outputs.version` 输出供 `cross-compile` 等下游使用；Windows 发布 job 再把同一来源版本以环境变量 `CLEAN_VER` 传给 PowerShell（不做源码插值，并开启 `$PSNativeCommandUseErrorActionPreference` 让原生命令非零立即失败）。
  - 发布溯源与并发安全：远端 tag 若已存在，其解析到的 commit 必须与当前构建 commit 完全一致，否则无论 `allow_overwrite` 为何都拒绝发布（`allow_overwrite=true` 仅限同 commit 覆盖），避免二进制与 tag 源码错配；手动发布通过 `concurrency` 全局串行排队且不互相取消（push/PR 按 ref 分组），GitHub `Latest` 仅在当前版本 ≥ 远端最新 semver（或远端尚无 Latest）时设置，低版本不会抢走 Latest。Release 说明自动取上方「中文介绍」一节。

## 许可证 / License

[MIT](LICENSE)
