# Aria2Manager

## 中文介绍

**Aria2Manager 是给 `aria2c.exe` 配的纯 C11 + Win32 单文件绿色托盘管家**：官方 Release 采用 MinGW 构建链接系统自带的 `msvcrt.dll`（约 125 KB / 122 KiB 量级，只依赖 Windows 系统 DLL、零第三方运行库安装）；CI 同时保留 MSVC `/W4 /WX` 编译与 Windows 单元测试门禁，本地也可用 `build_msvc.bat` 编出 `/MT` 静态 CRT 独立 EXE。

<!-- release-notes:start -->
### 快速上手与亮点

- **无黑框、不留孤儿**：用 `CREATE_NO_WINDOW` 静默启动 `aria2c`，放进 Win32 Job Object（`KILL_ON_JOB_CLOSE`）；即使管理器被强杀，也不会留下孤儿下载进程。
- **退出先存进度**：点「退出」或 Windows 关机时，先经本机 JSON-RPC 调 `saveSession` 保存会话再发 `shutdown`，统一有界时间预算（远低于 Windows 5 秒关机时限），超时强杀兜底；配置损坏或状态降级时如实提示。
- **崩溃退避、改配置重试**：异常退出按 1→2→4→8 秒指数退避重试，第 5 次连续失败熔断暂停并在托盘显示原因；`aria2.conf` 内容真正变化时自动解除暂停、恢复重试。
- **常驻轻量、托盘工具齐全**：约 0.5–1.5 MB 空闲内存、支持 EcoQoS；双击图标打开实时日志（`Ctrl+A`/`F5`/`Esc`），右键启停/重启、编辑配置、一键多镜像更新 BT Tracker（RPC 热生效）、清空日志、开关开机自启。

**30 秒上手**（默认下载到程序目录下的 `./downloads`，不改配置也能开箱即用）：

1. 从 [Releases](https://github.com/snhun/Aria2Manager/releases) 下载 `Aria2Manager.exe`（或完整 zip，内含 `aria2.conf.example` 与说明），或按下方说明自行编译。
2. 从 [aria2 官方 Releases](https://github.com/aria2/aria2/releases) 获取 Windows x64 版 `aria2c.exe`（推荐 1.36+），与管理器放在同一可写目录（不要放需要管理员权限的 `C:\Program Files\`）。
3. 将 [`aria2.conf.example`](https://github.com/snhun/Aria2Manager/blob/main/aria2.conf.example)（zip 内已附）复制为同目录 `aria2.conf`（保存为 UTF-8 或 ANSI 纯文本），双击 `Aria2Manager.exe`，托盘出现图标即已开始托管。
<!-- release-notes:end -->

### 使用注意与边界

- **改配置生效**：`aria2c` 只在启动时读配置（Tracker 更新除外，可 RPC 热生效）；管理器按内容哈希监听 `aria2.conf`，变化后托盘提示「重启 Aria2（应用新配置）」（监听出错或断连会自动降级轮询并自愈恢复）；每次启动前强制重读磁盘配置，不用旧缓存覆盖新配置。
- **RPC 依赖与降级边界**：优雅刷盘/退出与 Tracker 热更新需 `enable-rpc=true` 且 `rpc-secure=false`；关闭 RPC、开启 HTTPS（`rpc-secure=true`）或密钥 ≥256 字节超长时跳过 RPC，直接有界结束进程并在托盘/气泡说明原因。
- **配置与密钥长度上限**：配置超过 512 KB（管理器解析上限，非 `aria2c` 限制）会拒绝托管启动以防误杀丢进度；`rpc-secret` 建议 1–255 字节，超长会被标记为不支持 RPC 认证并跳过 RPC。
- **写盘位置与编码保护**：管理器自身日志/会话/转储默认在程序目录，下载文件写入 `dir=` 目录；自定义外部路径按配置写入，但 UNC 网络路径不预建目录以防卡死 UI。Tracker 更新遇到 UTF-16 编码（如 PowerShell `Out-File` 默认输出）或含 NUL 字节的配置、或合并后超过 512 KB 时拒绝改写并保留原文件。
  除勾选「开机自启动」写 `HKCU` Run 外不写注册表。
- **会话文件配对**：`input-file` 与 `save-session` 都不写时默认配对程序目录的 `aria2.session` 闭环；自定义 `input-file` 而省略 `save-session` 时不覆写清单也不写无人读取的旁挂文件；
  `save-session=` 留空则关闭自动保存（详见 [aria2.conf.example](aria2.conf.example) 注释）。
- **单实例与日志**：全局单实例（不同目录的第二份会唤醒已有实例后退出）；日志超 8 MB 在下次启动前轮转为 `aria2.log.1`；崩溃转储位于 `crashdumps\`（保留最近 2 份）。

### RPC 与密钥

- **CORS 不是鉴权**：`rpc-allow-origin-all=false` 只挡网页 JS 读取响应，挡不住恶意网页用 `text/plain` 盲发 POST（CSRF）；真正防护是 `rpc-secret` 配合默认 `rpc-listen-all=false` 仅监听本机回环。
- **默认自动随机密钥**：当 `enable-rpc=true`、`rpc-secure=false`、`rpc-allow-origin-all=false` 且未填 `rpc-secret` 时，管理器每次启动自动生成 32 位十六进制随机 token 经命令行传给 `aria2c` 并供自身 RPC 使用（不写回配置）。
  代价：外部 RPC 客户端或 AriaNg 不知道此临时密钥——不开跨源却需外部客户端连接时，应在配置中显式设置自定义 `rpc-secret`。
- **接 AriaNg 或开启跨源时**：使用 AriaNg 或开启 `rpc-allow-origin-all=true` 必须设自定义强随机 `rpc-secret`（1–255 字节）并在前端填相同 token；自定义密钥永不被管理器覆盖。`rpc-secure=true` 不受支持。

### 代码怎么分层

核心逻辑与 Win32 边界分离，纯 C 内核不依赖 Windows 即可单测与跑 ASan/UBSan：

| 层 | 模块 | 职责 |
| :--- | :--- | :--- |
| 纯 C11 内核 | `conf_text`、`rpc_proto`、`retry`、`text_util` | 配置解析/清洗、RPC 报文校验、退避状态机、文本处理 |
| Win32 边界层 | `tray`、`aria2_proc`、`conf_watch`、`tracker_updater` 等 | 托盘与关机时序、进程托管、配置监听、Tracker 更新、日志与崩溃转储 |

灵感来源：[alexhua/Aria2-Manager](https://github.com/alexhua/Aria2-Manager)、[phuslu/taskbar](https://github.com/phuslu/taskbar)。

## English

**Aria2Manager is a tiny C11 + Win32 supervisor for `aria2c.exe`.** Official Release EXE: MinGW linking system `msvcrt.dll` (~125 KB / ~122 KiB,
  system DLLs only, zero runtime install); CI also runs MSVC `/W4 /WX` build & Windows tests; local `build_msvc.bat` builds `/MT` static CRT EXE.

- **Silent, no orphans**: `CREATE_NO_WINDOW` + Job Object (`KILL_ON_JOB_CLOSE`); force-killing the manager never orphans `aria2c`.
- **Save before exit**: bounded RPC `saveSession` then `shutdown` (well under Windows' 5 s limit), kill fallback, honest status notices.
- **Crash backoff**: 1→2→4→8 s retries, pause on 5th consecutive failure; real `aria2.conf` edits resume retries.
- **Light tray toolkit**: ~0.5–1.5 MB RAM, EcoQoS; tray tools: logs, start/stop/restart, edit config, Tracker update (RPC hot-apply), autostart. Downloads: `dir=`
  (default `./downloads`).

**Quick Start**:

1. Get `Aria2Manager.exe` (or zip) from [Releases](https://github.com/snhun/Aria2Manager/releases).
2. Put x64 `aria2c.exe` (1.36+) from [aria2 Releases](https://github.com/aria2/aria2/releases) in a writable folder (not `C:\Program Files\`).
3. Copy [`aria2.conf.example`](aria2.conf.example) to `aria2.conf` (UTF-8/ANSI); run `Aria2Manager.exe`.

**Key limits & RPC secret**:

- **Limits & RPC**: >512 KB config refused; hash edits prompt restart (self-healing polling). Needs `enable-rpc=true`, `rpc-secure=false`; RPC off, `rpc-secure=true`
  (unsupported), or secret ≥256 B skips RPC with notice (keep 1–255 B).
- **CORS ≠ auth**: `rpc-allow-origin-all=false` blocks reading responses, not blind `text/plain` POSTs; use `rpc-listen-all=false` + `rpc-secret`.
- **Random token**: local RPC + CORS off + omitted secret → fresh 32-hex token per start (not written to config). Set custom `rpc-secret` (never overwritten) for
  external clients, AriaNg, or `rpc-allow-origin-all=true`.
- **File guards**: logs/session/dumps stay in app folder (UNC not pre-created); Tracker updates refuse UTF-16, NUL bytes or >512 KB results.
- **Sessions & lifecycle**: omit `input-file` and `save-session` → `aria2.session` pair; custom `input-file` alone → no overwrite/sidecar; `save-session=` → auto-save
  off. Single instance; >8 MB log rotates to `aria2.log.1` on next start; 2 dumps in `crashdumps\`; `HKCU` Run only for autostart.

## 构建、测试与发布 / Build, Test & Release

- **Windows 构建**：`build_mingw.bat`（MinGW 构建，链接系统 `msvcrt.dll`，与官方 Release 一致）或 `build_msvc.bat`（本地 MSVC `/MT` 静态 CRT 构建，保留给习惯 MSVC 的开发者），均可传版本参数（如 `build_mingw.bat 1.1.3`）；脚本会预检依赖并把 exe 复制到当前目录（注意别覆盖正在运行的实例）。
- **跨平台单测**：纯 C 4 模块测试 + 非 Windows 2 组 Win32/Winsock 桩测试（`proc_mock`、`conf_watch`，共 6 组；Windows 为 4 组）：

  ```bash
  cmake -B build-tests -DCMAKE_BUILD_TYPE=Debug
  cmake --build build-tests
  ctest --test-dir build-tests --output-on-failure --no-tests=error
  ```

- **CI 与发布**：push(`main`)/PR 自动跑门禁（不发布 Release）：`cross-compile` 一个 job 内完成 MinGW `-Werror` 交叉编译与 cppcheck 严格检查（合并 apt 安装减少 runner/更新冗余）并上传 MinGW EXE，`unit-test` 跑 Linux Debug/ASan；`build-and-release` 在 Windows 上跑 MSVC `/W4 /WX` 编译与单测后下载该 MinGW EXE 打包，手动 `workflow_dispatch` 可选发布。
- **版本与 tag 溯源**：版本须为 ASCII `X.Y.Z`（每段 `0..65535`、禁前导零，可带单个 `v` 前缀）；远端 tag 若已存在必须指向当前构建 commit，拒绝跨提交覆盖（含 `allow_overwrite=true`）；发布全局串行，低版本不抢占 `Latest`。
- **Release Notes 生成**：顶部放手动填写的 `release_notes`，主体取 README 的 `release-notes` 标记块（缺失或顺序错误即报错终止），底部自动附精确 EXE 体积、提交链接与 SHA-256 校验提示。

## 许可证 / License

[MIT](LICENSE)
