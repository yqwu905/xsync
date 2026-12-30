# xsync

轻量级、零内存泄漏的原生 C++17 / Qt6 Widgets 文件传输工具，专为替代容易内存膨胀变卡的 Xftp 而设计。

A lightweight, leak-free native C++17 / Qt6 Widgets alternative to Xftp supporting Local ↔ Remote and Remote ↔ Remote transfers with automatic protocol negotiation.

## 核心特性 (Key Features)

- **智能协议协商与自动降级**
  - **本地 ↔ 远端**：自动探测两端能力，自动模式下，目录优先整批使用 rsync。独立传输的非空文件小于 32 MiB 时优先用 SFTP 复用连接，较大的文件在双方支持时优先用 `rsync`（支持断点续传 `--partial`、增量同步、压缩、Windows cwRsync/MSYS2/WSL 路径自动转换与密码 `SSH_ASKPASS`），否则无缝降级至内置 `libssh2` SFTP，若远端禁用了 SFTP 子系统则进一步降级至原生 SCP。
  - **远端 ↔ 远端 (Remote ↔ Remote)**：默认优先尝试**远端直连**（源服务器直接 `rsync` / `scp` 到目标服务器，走内网不绕本地），若网络不通或未配置互信免密，自动降级为**本地零落盘流式中转**（按文件大小分配 4–256 KiB 的应用层缓冲区，边读边写，无需临时文件）。
- **彻底解决 Xftp 内存泄漏痛点**
  - 扁平 `std::vector<FileEntry>` 虚拟表格模型（无 `QStandardItem` 对象爆炸），离开大目录自动回收堆内存。
  - 静态 SVG 图标缓存（无 Windows Shell COM / GDI 句柄泄漏）。
  - 多窗口共享一份传输任务数据。队列按文件进度变化更新目录汇总，同一面板在 250 毫秒内合并多次传输完成后的刷新请求。
  - 传输队列使用自定义 `QStyledItemDelegate` 绘制进度条（无行级 `QProgressBar` 控件泄漏），完成历史严格有界自动淘汰（默认上限 500 条），日志严格限制 1000 行。
  - 所有 `libssh2` 会话、通道、SFTP 句柄均为严格 RAII 管理；状态栏实时显示进程 RSS 内存并支持一键压缩缓存。
- **Xftp 风格高效交互**
  - **双栏多标签 + 多窗口传输**：左右任意一侧均可开多个标签（每个标签独立为本地或任意远端机器），`Ctrl+N` 随时开新独立窗口，共享机器配置与并发传输队列。
  - **注册远端机器 (Session Manager)**：分组管理、关键词搜索、一键导入 `~/.ssh/config`、支持密码（Windows DPAPI / Linux AES-256-GCM 加密落盘）、私钥（ED25519 / ECDSA / RSA）、SSH Agent、JumpHost 跳板机与实时协议探测测试。
  - **按机器独立的路径收藏夹 (`☆` / `★ ▾` / `Ctrl+D`)**：支持为每台远端机器与本地分别收藏常用路径，下拉一键直达，右键文件夹可快速收藏，支持收藏夹管理器编辑与排序。
  - **目录传输**。自动或 rsync 优先模式下，本地与远端之间的每个目录作为一个任务传输。双方支持时只启动一次 rsync，保留增量比较，状态栏显示正在处理的文件。传输菜单中的“启用 rsync 传输压缩”默认关闭。连接探测期间协议列显示横线，实际回退原因见活动日志。
  - **传输队列**。选中行后可以暂停、继续或从队列删除。整目录任务按目录操作，想逐个控制文件可以先选择 SFTP 或 SCP。全部暂停会中断正在传输的任务并停止调度，全部继续会保留先前单独暂停的任务。恢复时 rsync 重新比较目录并利用保留的部分文件，其他协议可能从头传输。
  - **直接拖拽 (Drag & Drop)**：支持从 Windows 资源管理器直接拖文件/文件夹到远端窗口上传，支持左右栏、跨标签和跨窗口拖拽。同一台本机，或通过相同 SSH 端口、账号和跳板访问的同一服务器内，拖拽会直接移动。跨服务器拖拽会复制。
  - **本地 `Ctrl+C` / `Ctrl+V`**：在 Windows 资源管理器中 `Ctrl+C` 复制文件/文件夹后，切到 `xsync` 任意远端窗口按 `Ctrl+V` 即可直接上传；也支持在 `xsync` 窗口之间 `Ctrl+C` / `Ctrl+X` / `Ctrl+V`（含远端到远端）。

- **临时打开文件**：在文件上右键选「打开」或「打开方式」。远端文件会先下载为本地临时副本，退出 xsync 时清理。对副本的修改不会上传。
- **恢复工作区**：退出后重新打开 xsync，可从「文件 → 恢复上次工作区」打开上次最后一个窗口中的本地标签页和已注册会话。快速连接请先保存为主机，才能在下次恢复。
- **界面语言**：在「视图 → 语言」选择简体中文或 English，重启后生效。
- **Windows 任务栏进度**：每个窗口的任务栏图标按字节显示共享队列的总进度。扫描目录或总大小未知时显示滚动进度条，暂停时显示黄色，队列空闲后自动清除。
- **Windows 本地与共享目录复制**：大于 256 KiB 且目标文件尚不存在时使用 `CopyFileExW`，由 Windows 协调本地磁盘或 SMB 复制，支持进度与取消。覆盖已有文件和复制小文件时按块读写。
- **Windows 共享文件夹**：在本地面板输入 UNC 路径（如 `\\server\share`）或 `smb://server/share`。

## 常用快捷键 (Shortcuts)

| 快捷键 | 功能 |
|---|---|
| `Ctrl+O` | 打开会话管理器（注册/连接远端机器） |
| `Ctrl+N` | 打开新的独立传输窗口 |
| `Ctrl+T` | 在当前侧新建本地标签页 |
| `Ctrl+D` | 收藏当前路径到当前主机收藏夹 |
| `Ctrl+C` / `Ctrl+X` / `Ctrl+V` | 复制 / 剪切 / 粘贴文件（完全兼容 Windows 资源管理器） |
| `Ctrl+Enter` | 传输选中文件到对侧窗口 |
| `F5` | 刷新当前目录 |
| `F2` / `Del` / `Backspace` | 重命名 / 删除 / 返回上级目录 |
| `Ctrl+H` | 显示或隐藏点文件（隐藏文件） |

## Windows `.exe` 获取与本地构建

### 方式一：从 GitHub Actions / Releases 直接下载
推送至 GitHub 后，`.github/workflows/build-windows.yml` 会自动在 `windows-latest` 上使用 MSVC 2022 + Qt 6.8.3 + OpenSSL 3 + libssh2 编译并产出：
- `xsync-windows-x64-portable.zip`（解压即用，双击 `xsync.exe` 运行）
- `xsync-windows-x64-setup.exe`（Windows 安装包）

> **Windows 启用本地 `rsync` 提示**：如果系统 PATH 中已有 `rsync.exe`（如 Git Bash / MSYS2 / cwRsync），或将 `cwRsync` 放到 `xsync.exe` 同级的 `bin\rsync.exe`，或已安装 WSL 并装有 `rsync`，`xsync` 会自动识别并优先启用；否则自动无缝降级为高速内置 SFTP。

### 方式二：在 Windows 本地一键编译
前置条件：Visual Studio 2022 (C++ Desktop), CMake, Ninja, Qt 6.8 (MSVC2022 x64), OpenSSL 3 x64。
```powershell
.\scripts\build_windows.ps1 -QtDir "C:\Qt\6.8.3\msvc2022_64"
```

### 方式三：在 Linux 上交叉编译 Windows `.exe`（llvm-mingw + Qt 6.8）
无需 Windows 环境，通过 `llvm-mingw` UCRT + Qt 6.8.3 `win64_llvm_mingw` + 静态 OpenSSL 3 / zlib / libssh2 即可直接交叉编译产出便携版 `xsync.exe` 与 `dist/xsync-windows-x64-portable.zip`：
```bash
./scripts/cross_build_windows.sh
```

### Linux 本地编译与测试
```bash
./scripts/build_linux.sh
```

### 可选的 SFTP 和 rsync 回环测试

在运行本机 OpenSSH 服务的测试机上，设置 `XSYNC_TEST_SSH_PORT`、`XSYNC_TEST_SSH_USER` 和 `XSYNC_TEST_SSH_KEY`（测试私钥文件路径），再运行 `ctest --test-dir build -R test_transfer_local -V`。测试连接 `127.0.0.1`，要求 SSH 用户可访问同一临时目录。它会在复用的连接上校验空文件、小文件、跨缓冲区文件和 SFTP 中转的内容。未设置端口时自动跳过该用例。双方已安装 rsync 且 OpenSSH 可使用该密钥登录时，额外设置 `XSYNC_TEST_RSYNC=1` 可验证整目录上传、重复同步和下载。

## 同名文件夹传输

目标已有同名文件夹时，可以合并、替换或跳过。合并保留目标独有的文件，同名文件按传输协议处理。替换会先把整个旧目录移到同级的 `xsync-backup-…` 目录，传输成功后会自动删除临时备份。传输失败或取消时可在队列和活动日志中查看临时备份路径。远端替换需要 SFTP。

## Windows 应用内更新

在 **帮助 → 检查更新** 查看上游 GitHub 的最新正式版本。安装版可点击 **下载并安装**，xsync 会检查安装包大小和 SHA-256，等传输队列空闲后退出并启动安装器。关闭更新窗口可取消尚未安装的更新。便携版可用同一入口下载新版 ZIP，再解压到新的目录。

## 本机 MCP（试用）

Windows 上打开 **帮助 → Agent / MCP**，点击 **启动服务**，然后复制客户端配置。Agent 使用该配置启动同一个 xsync 可执行文件，通过标准 MCP stdio 协议发现工具并提交传输。每次提交都需要在 xsync 中确认。

[查看 Windows 接入步骤、客户端配置和 MCP 工具接口](docs/mcp.md)。同一份说明也内置于应用，并通过 MCP 的 `resources/list` 和 `resources/read` 提供。
