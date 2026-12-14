# xsync 本机 MCP / Local MCP

## 在 Windows 上接入

1. 在 xsync 打开 **帮助 → Agent / MCP**，点击 **启动服务**。
2. 点击 **复制客户端配置**。把其中 `xsync` 的 `command`（已安装的 EXE 的绝对路径）和 `args`（`["--mcp"]`）给 Agent 或填进其 MCP 客户端。选择 **stdio** 传输方式。复制的是通用 JSON 示例，配置文件的具体结构由客户端决定。
3. 保持 xsync 打开。让 Agent 先调用 `list_sessions`。提交传输后，Windows 会提示等待确认。点击通知可打开确认框，或点击闪烁的任务栏图标，再核对来源和目标。完成或失败时查看传输队列及桌面提示。

桌面和运行 MCP 客户端的进程必须在同一台 Windows 电脑、同一个系统用户下运行。Windows 上请先打开配置中指定的 xsync.exe，再连接客户端。关闭此路径下的最后一个桌面实例时，所有关联的 MCP 桥接进程都会退出。重开桌面并启动服务后，如客户端未自动重连，请重新连接。服务默认关闭。停止服务会中断等待确认的请求，已加入队列的传输会继续。

## Agent integration

Start the desktop service from **Help → Agent / MCP**. Import the copied configuration or launch its `command` and `args` directly with piped stdin and stdout. The desktop and client must run on the same PC under the same OS user. Clients must support local MCP over stdio, or implement the stdio protocol below. On Windows, closing the last desktop instance for that executable also closes its stdio bridges. Reconnect the client after restarting the desktop service if needed.

- Send newline-delimited UTF-8 JSON-RPC 2.0 messages to the process's stdin. Read one JSON-RPC response per line from stdout.
- Send `initialize` and use the returned protocol version. Then send `notifications/initialized` without an ID, and call `tools/list` to discover the current tools and input schemas.
- Call tools with `tools/call` and parameters `name` and `arguments`. The first `result.content` item is a text block containing a JSON object. Check `result.isError` as well as top-level JSON-RPC errors.
- This guide is also discoverable through `resources/list` and `resources/read` at `xsync://mcp/guide`.
- Give `submit_transfer` at least 150 seconds in the client. It waits for desktop approval for up to two minutes. If a connection times out after approval, check the visible queue before resubmitting to avoid duplicates.

| Tool | Arguments and result |
| --- | --- |
| `list_sessions` | No arguments. Returns `sessions` with each registered session's `id`, `name`, and `group`. Use the ID to disambiguate duplicate names. |
| `submit_transfer` | Supply `sessionId`, `direction` (`upload` or `download`), `sourceKind` (`file` or `directory`), `localPath`, and `remotePath`. Both paths must be absolute and visible to xsync. The receiving path is a directory. For a download, the local destination directory must already exist. Returns `transferId` and `kind` once queued. |
| `transfer_status` | Supply `transferId`. Returns `status`, `progressPercent`, byte counters as decimal strings, speed in bytes per second, and any error message. A directory batch also returns file counts and a `backupPath` while a temporary backup exists. |
| `cancel_transfer` | Supply `transferId`. A true `cancelRequested` acknowledges the request. Poll status for the final outcome. |

Example upload call, after obtaining the session ID:

```json
{"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"submit_transfer","arguments":{"sessionId":"<registered-session-id>","direction":"upload","sourceKind":"directory","localPath":"D:\\Images\\Samples","remotePath":"/data/images"}}}
```

A submitted transfer needs confirmation in the desktop. If the destination already contains a folder with the same name, wait for the desktop user to choose merge, replace, or skip. Poll every few seconds until the state is `completed`, `failed`, or `canceled`. IDs refer to MCP jobs in the current desktop process and expire when the jobs leave the queue. Desktop notifications are separate from tool responses. On Windows, a background approval request can also flash the taskbar. Clicking the notification brings a pending approval to the front.
