# sjtu-pan-mount

把交大云盘（pan.sjtu.edu.cn）挂载成 Windows 本地盘符，在资源管理器和任意软件里直接读写。

基于 [WinFsp](https://winfsp.dev)：本仓库只有用户态程序 `panfs.exe`，不含内核驱动（驱动由 WinFsp 提供）。
它作为 [J-AIDE](https://github.com/SJTU-Geek/J-AIDE) 的子模块（`packages/sjtu-pan-mount`）使用，也可以单独运行。

> 状态：语义层有单元测试；WinFsp 挂载通过冒烟测试和 winfsp-tests；已在真实交大云盘上验证读写、上传、
> 冲突和凭据刷新（见「测试」）。J-AIDE 内的完整流程尚未验证，见文末「尚未验证」。

## 结构

```
native/
  src/core/     可移植的语义层：目录缓存、按块读缓存、本地写缓存、上传队列（Linux 上也能编译和测试）
  src/smh/      云盘后端（腾讯 SMH 接口，WinHTTP）
  src/winfsp/   WinFsp 原生接口（FSP_FILE_SYSTEM_INTERFACE）适配
  src/rpc/      JSON-RPC 2.0 分发（可移植，有单元测试）
  src/main.cpp  panfs.exe：参数解析 + 协议方法实现
  tests/        语义层测试（内存后端，带故障注入）
scripts/        构建脚本
```

云盘只支持整文件上传和 Range 下载，所以设计是：读按 1 MiB 块按需下载并缓存；写先落到本地稀疏缓存文件，
最后一个句柄关闭后延迟上传（一直开着的文件在 30 秒没有写入后上传）；改已有文件的一部分时只下载被部分覆盖的块，
上传前再补齐其余块。没传完的文件记在本地日志里，进程退出或崩溃后下次启动续传。

## 文件操作语义

| 操作 | 行为 |
|---|---|
| 部分读取 | 只下载涉及的块；顺序读会预读；读到一半发现云端内容已变，返回错误而不是混合两个版本 |
| 新建文件 | 只建在本地，关闭后上传（不会先传一个 0 字节文件） |
| 新建文件夹 | 同步在云端创建，重名返回「已存在」 |
| 覆盖 / 截断 | 本地截断并标脏，不下载旧内容 |
| 局部写入 | 只下载被部分覆盖的块；上传前补齐未改动的块 |
| 改大小 | 只动本地缓存；截断后再扩展的部分保证是 0 |
| 改时间 / 属性 | 云端存不了。修改时间、只读 / 隐藏 / 系统 / 存档属性和预分配大小在本次挂载内保持（只读会阻止写入和删除），卸载后丢失 |
| 刷盘 | 数据写入本地日志，崩溃或退出后下次挂载继续上传；上传本身是异步的 |
| 删除 | 文件夹非空时拒绝（删除前强制向云端确认，`FILE_DELETE_ON_CLOSE` 同样检查）；删除进云盘回收站；没上传过的文件不产生任何请求 |
| 重命名 / 移动 | 支持覆盖已有文件（包括仍被内存映射的文件）；不允许覆盖文件夹；仅大小写不同的改名可用 |
| 安全保存 | 「写临时文件 → 改名覆盖原文件」的序列只上传最终文件，临时文件名不会出现在云端 |
| 冲突 | 上传前比对云端版本（ETag）；被别人改过则不覆盖，把本地版本另存为「xxx (冲突副本 时间).ext」 |
| 一直开着的文件 | 编辑器长时间持有句柄时，30 秒没有新写入就上传；上传过程中又被写入则作废这次上传、稍后重传 |
| Office 锁文件 | `~$*`（Microsoft Office）和 `.~lock.*#`（LibreOffice）只存在本地，不上传，避免别的设备误以为文档正在被编辑 |
| 卸载 | 先停止接收新的读写，再给待上传文件一段时间；没传完的留在日志里下次续传 |

错误会映射成对应的 Windows 错误码（不存在、已存在、目录非空、磁盘已满、网络不可达、超时等）。
`Cleanup` 阶段的失败（删除失败、上传失败）无法返回给调用程序，改为通过事件通知宿主，并且不丢数据：
上传失败会退避重试，删除失败的条目会重新出现。

## 构建

需要 Visual Studio 2022 生成工具（C++）和 CMake 3.20+。

```powershell
./scripts/build.ps1        # 产出 dist/panfs.exe，并运行测试
```

脚本会下载 WinFsp 安装包并只解出 SDK（头文件和导入库），不会在机器上安装任何东西。
运行 `panfs.exe` 则需要安装 WinFsp（`winget install WinFsp.WinFsp`，需要管理员权限）。

只跑语义层测试（Linux / WSL）：

```sh
cd native
g++ -std=c++20 -pthread -O1 -g -fsanitize=address,undefined src/core/*.cpp tests/vfs_tests.cpp -o vfs_tests && ./vfs_tests
```

## 运行

`panfs.exe` 由宿主进程启动，通过 stdin/stdout 上的 JSON-RPC 2.0 控制（见下节）。命令行只放进程级配置：

```
panfs.exe --mem                   # 内存演示后端，不需要账号，用来验证 WinFsp 这一层
panfs.exe --cache-dir D:\cache    # 真实云盘；凭据通过 setCredentials 请求传入
```

其余参数见 `panfs.exe --help`（缓存上限、目录缓存时间、并行上传数等）。挂载点、卷标、只读在 `mount` 请求里指定。

## 与宿主的协议

[JSON-RPC 2.0](https://www.jsonrpc.org/specification)，每行一条消息（与 LSP、MCP 的 stdio 传输相同的思路，但不带 `Content-Length` 头）。
stdin 是宿主到 panfs，stdout 是 panfs 到宿主，stderr 只有非结构化的诊断信息。不支持批量请求。当前协议版本为 `1`。

一次典型的会话：

```jsonc
→ {"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":1,"clientInfo":{"name":"j-aide"}}}
← {"jsonrpc":"2.0","id":1,"result":{"protocolVersion":1,"serverInfo":{"name":"panfs","version":"0.3.0"},"capabilities":{"winfsp":true,"backend":"pan.sjtu.edu.cn"}}}
→ {"jsonrpc":"2.0","id":2,"method":"setCredentials","params":{"accessToken":"…","libraryId":"…","spaceId":"…","userToken":"…"}}
← {"jsonrpc":"2.0","id":2,"result":{}}
→ {"jsonrpc":"2.0","id":3,"method":"mount","params":{"mountPoint":"Z:"}}
← {"jsonrpc":"2.0","id":3,"result":{"mountPoint":"Z:"}}
← {"jsonrpc":"2.0","method":"upload/done","params":{"path":"/报告.docx","durationMs":312,"pendingUploads":0}}
→ {"jsonrpc":"2.0","id":9,"method":"shutdown","params":{"flushTimeoutMs":15000}}
← {"jsonrpc":"2.0","id":9,"result":{"pendingUploads":0}}
```

### 请求（宿主 → panfs）

| 方法 | 参数 | 结果 | 说明 |
|---|---|---|---|
| `initialize` | `protocolVersion`（必填）、`clientInfo` | `protocolVersion`、`serverInfo`、`capabilities.winfsp`、`capabilities.backend` | 必须是第一条请求；之前的其他请求返回 `-32002` |
| `setCredentials` | `accessToken`、`libraryId`、`spaceId`（必填）、`userToken` | `{}` | 云盘空间凭据（约 30 分钟有效），过期前或收到 `auth/required` 时重新下发 |
| `mount` | `mountPoint`（如 `"Z:"`，缺省取第一个空闲盘符）、`volumeLabel`、`readOnly` | `mountPoint` | 同一时间只能挂载一个 |
| `status` | — | `mounted`、`mountPoint`、`pendingUploads` | |
| `refresh` | — | `{}` | 丢弃目录缓存，下次访问重新列目录 |
| `unmount` | `flushTimeoutMs` | `pendingUploads` | 先停止读写，再最多等这么久让待上传文件传完；没传完的留在日志里 |
| `shutdown` | `flushTimeoutMs` | `pendingUploads` | 卸载（如已挂载）后回复，然后进程退出 |

`mount`、`unmount`、`shutdown` 依次在单独的线程里执行，等待上传期间仍可以处理 `setCredentials` 和 `status`。

通知 `exit`（不带 `id`）和关闭 stdin 效果相同：立即卸载、不等上传，然后退出，盘符不会在宿主退出后残留。

### 通知（panfs → 宿主）

| 方法 | 参数 |
|---|---|
| `auth/required` | — 凭据缺失或被服务端拒绝，宿主应调用 `setCredentials` |
| `upload/queued`、`upload/started`、`upload/done`、`upload/failed` | `path`、`pendingUploads`；`started` 带 `size`，`done` 带 `durationMs`，`failed` 带 `reason`（会自动重试） |
| `file/conflict` | `path`、`savedAs`：云端已被修改，本地版本另存为冲突副本 |
| `file/deleteFailed` | `path`、`reason`：删除无法同步到云端，条目会重新出现 |
| `journal/recovered`、`journal/recoverFailed` | `path`（`reason`）：上次未传完的文件继续上传 / 无法恢复 |
| `log` | `level`、`message`、`path` |

所有通知的 `pendingUploads` 都是当时的准确值，宿主不需要自己计数。

### 错误

标准错误码：`-32700` 解析错误、`-32600` 无效请求、`-32601` 方法不存在、`-32602` 参数错误、`-32603` 内部错误；
`-32002` 未初始化（与 LSP 相同）。操作本身失败时返回 `-32000`，原因在 `error.data.reason`：

| `reason` | 含义 |
|---|---|
| `unsupportedProtocol` | 协议版本不匹配，`data.supported` 列出支持的版本 |
| `winfspMissing` | 未安装 WinFsp |
| `mountFailed` | 挂载点不可用（被占用等），`data.ntstatus` |
| `cacheDir` | 缓存目录无法创建 |
| `alreadyMounted` / `notMounted` | 状态不符 |
| `shuttingDown` | 已在关闭 |

凭据只经 stdin 传递，不出现在命令行和日志里。

## 性能

在校外网络通过真实交大云盘测得（2026-11，单台 Windows 11 机器；直接调用接口单连接下载约 68~78 MB/s）：

| 场景 | 优化前 | 现在 | 做法 |
|---|---|---|---|
| 上传单个 64 MB 文件 | 12.5 MB/s | 41~48 MB/s | 每个文件 4 个分块并行上传（服务端单连接上传约 17 MB/s）；全局同时最多 8 个分块 |
| 上传 40 个 16 KB 文件 | 165 ms/个 | 21 ms/个 | 6 个文件并行上传；直接使用启动分块上传时返回的上传地址，每个文件少一次请求 |
| 冷缓存顺序读 64 MB | 49 MB/s | 64~66 MB/s | 连续读取时预读窗口按 2、4、8、16 MB 翻倍，一次请求取完（每次请求约 30 ms 固定开销）；随机读不预读 |
| 冷缓存随机读 4 KB | 20 ms | 20 ms | 只取所在的 1 MB 块 |

`--upload-workers` 可调整并行上传的文件数。`uploadDone` 事件的 `detail` 带有实际上传耗时。

## 测试

| 层次 | 方式 | 结果 |
|---|---|---|
| 语义层 | `native/tests/vfs_tests.cpp`，内存后端 + 故障注入；Linux 下跑 ASan/UBSan/TSan，Windows 下 MSVC | 全部通过 |
| 协议 | `native/tests/rpc_tests.cpp`（分发层）；J-AIDE 的 `pnpm test:pan-mount`（客户端单元测试 + 对真实 panfs.exe 的端到端测试） | 全部通过 |
| WinFsp 挂载 | `scripts/smoke-test.ps1 -Drive J:`，对 `panfs.exe --mem` 挂载的盘做 37 项读写、覆盖、截断、改名、安全保存、删除、共享模式、大目录检查；PowerShell 5.1 和 7 各跑一遍 | 37/37 |
| WinFsp 挂载 | WinFsp 官方 [winfsp-tests](https://github.com/winfsp/winfsp/releases) 2.1，`--external --resilient`，每个用例单独进程 | 56/78，其余 22 项见下 |
| 真实云盘 | 冒烟测试（`-ManyFiles 50`），只读检查（配额、列目录、部分读取与直接下载比对 SHA-256） | 37/37 |
| 真实云盘 | 上传路径：每步等上传完成后绕过挂载盘直接调接口校验。覆盖中文名、空文件、9 MB 分块上传、局部修改后重传、改名 / 仅大小写改名 / 移动 / 文件夹改名、安全保存、云端被删时生成冲突副本、凭据被拒后自动恢复、Office 锁文件不上传、开着的文件空闲后上传、删除，以及结束时本地日志为空 | 23/23 |

失败的 22 项都是按设计不支持的功能：备用数据流 `stream_*`（15 项）、重解析点 `reparse_*`（4 项）、
ACL 相关的 `setsecurity_test`、`create_notraverse_test`、`getfileattr_test`（3 项）。

单个用例的跑法（需要把 WinFsp 的 `bin` 目录加进 `PATH`，并在挂载盘上的空目录里执行）：

```powershell
$env:PATH = "${env:ProgramFiles(x86)}\WinFsp\bin;$env:PATH"
cd J:\wt
winfsp-tests-x64 --external --resilient rename_test
```

## 已知限制

- 文件名大小写不敏感的比较只处理了 ASCII。
- 云端文件名里 Windows 不允许的字符（`: * ? " < > |` 等）显示为 Unicode 私有区字符。
- 不支持硬链接、符号链接 / 重解析点、备用数据流、ACL（固定为所有人完全控制）。
- 修改时间和文件属性只在本次挂载内保持。
- 同一文件的并发读写是串行的；上传是单线程的。
- 写入中途（还没关闭或刷盘）进程崩溃，这部分改动会丢失。

## 尚未验证

- 资源管理器和 Office 的交互使用：目前只用脚本和测试套件验证过。
- 在 J-AIDE 里登录后点「挂载到本地」的完整流程，以及长时间运行（空间凭据 30 分钟过期，由 J-AIDE 提前刷新）。

## 许可证

GPL-3.0。WinFsp 以 GPLv3 发布并带有开源软件例外条款，本项目作为开源软件链接其导入库。
`native/third_party/nlohmann/json.hpp` 为 MIT 许可证。
