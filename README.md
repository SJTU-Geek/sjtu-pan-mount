# sjtu-pan-mount

把交大云盘（pan.sjtu.edu.cn）挂载成 Windows 本地盘符，在资源管理器和任意软件里直接读写。

基于 [WinFsp](https://winfsp.dev)：本仓库只有用户态程序 `panfs.exe`，不含内核驱动（驱动由 WinFsp 提供）。
它作为 [J-AIDE](https://github.com/SJTU-Geek/J-AIDE) 的子模块（`packages/sjtu-pan-mount`）使用。

panfs 只负责**文件系统模型**：目录缓存、按块读缓存、本地写缓存、上传队列、冲突处理和 Windows 文件语义。
它不发任何 HTTP 请求；登录、凭据和所有对 pan.sjtu.edu.cn 的访问都由宿主（J-AIDE）完成。
panfs 通过 `remote/*` 请求让宿主去做云端操作，文件内容经 panfs 的缓存文件交接（见「与宿主的协议」）。

> 状态：语义层有单元测试；WinFsp 挂载通过冒烟测试和 winfsp-tests；已在真实交大云盘上、以 J-AIDE 的云端代码
> 作为宿主验证读写、上传、冲突和重新登录（见「测试」）。J-AIDE 界面内的完整流程尚未验证，见文末「尚未验证」。

## 结构

```
native/
  src/core/     可移植的语义层：目录缓存、按块读缓存、本地写缓存、上传队列（Linux 上也能编译和测试）
  src/host/     HostBackend：把云端操作变成发给宿主的 remote/* 请求
  src/winfsp/   WinFsp 原生接口（FSP_FILE_SYSTEM_INTERFACE）适配
  src/rpc/      双向 JSON-RPC 2.0（可移植，有单元测试）
  src/main.cpp  panfs.exe：参数解析 + 协议方法实现
  tests/        语义层测试（内存后端带故障注入；也经 fake_host.h 走完整的宿主协议和文件交接各跑一遍）
scripts/        构建脚本
```

## 数据怎么流动

三方：**应用**（资源管理器、播放器、Word……通过盘符读写）、**panfs**（文件系统，只和本机打交道）、
**J-AIDE**（唯一联网的一方）。每个被访问的云端文件在 panfs 的缓存目录里有一个对应的稀疏缓存文件。

读一个 1 GB 的文件（比如播放器从中间开始播）：

```
播放器读 J:\a.mp4 的第 500 MB  →  WinFsp  →  panfs：这一块不在缓存
panfs  →  J-AIDE：remote/read（路径、偏移 500 MB、长度 1~16 MB、缓存文件路径）
J-AIDE →  云盘：HTTP Range 请求，只下载这一段，直接写进缓存文件的同一偏移
J-AIDE →  panfs：完成（写了多少字节）
panfs  →  播放器：从缓存文件返回数据
```

不是「panfs 先把 1 GB 下载完再交给 J-AIDE」：下载的是 J-AIDE，而且只下载应用实际读到的部分（加顺序读的预读）；
读取数据的是应用，J-AIDE 只负责把数据放进缓存。播放器只看了 10 MB，就只下载约 10 MB、占约 10 MB 磁盘。

写一个文件（比如把 1 GB 的视频拷进 J:）：

```
资源管理器写 J:\b.mp4  →  WinFsp  →  panfs：写进缓存文件（这就是本地那一份，没有另外的复制）
按顺序写满第一个 4 MB 分块后  panfs  →  J-AIDE：remote/streamOpen（路径、缓存文件路径），开始分块上传
此后每写满一块  panfs  →  J-AIDE：remote/streamPart（块号、偏移、长度），J-AIDE 从缓存文件读这一块上传
上传落后超过 4 块（16 MB）时，panfs 让写入等着：复制的速度和进度就是上传的速度和进度
资源管理器关闭文件  →  panfs：发出最后一块和 remote/streamFinish，云端确认后才让关闭返回
```

所以复制对话框走完时文件已经在云端；点「取消」时复制程序会删掉写了一半的目标文件，panfs 随即
`remote/streamAbort`，云端什么也不留。实测 100 MB（CopyFileEx，也就是 `Copy-Item` 和资源管理器用的复制函数）：
复制用 1.9 秒，进度随上传均匀前进，返回时云端已是完整的文件；在 40 MB 处取消，本地和云端都没有残留。
以前复制 0.18 秒就「完成」，云端要到 5.7 秒后才有。

不走边写边传、仍在关闭 2 秒后整个上传的：小于 4 MB 的文件（复制一批小文件时并行上传更快，对话框会先于上传结束）、
盘内复制（见下）、修改已有文件、临时文件（`~` 开头或 `.tmp` 结尾：安全保存先写临时文件再改名覆盖原文件，
边写边传会让临时名先出现在云端、改名覆盖时也少了版本检查）、写入顺序被打乱或改写已上传部分的、写到一半被改名的，
以及同时已有 4 个文件在边写边传时的其他文件。这时由 J-AIDE 读缓存文件按 4 MB 分块并行上传（`remote/upload`），正式确认前问 panfs
「期间文件改过吗」（`upload/commit`）。

上传的是 J-AIDE，panfs 不上传。J-AIDE 自己的「云盘」页面里点上传，是从用户选的本地文件直接上传，不经过 panfs。

改一个已有大文件的一小部分（比如 10 GB 文件中间改几个字节）：panfs 只下载被改到的那个 4 MB 分块；上传时
告诉 J-AIDE 其余分块没变（`reuse`），J-AIDE 让存储服务端直接从原文件复制这些分块，只上传改动的那一块。
实测 40 MB 文件改 10 字节：下载 4 MB、服务端复制 9 块、上传 1 块，用时 0.8 秒（以前要下载剩下的 36 MB 再上传 40 MB）。

为什么能这样：云盘接口文档（智能媒资托管 SMH）只提供整文件上传（简单上传、表单上传、分块上传都必须传全所有分块），
没有局部更新接口。但交大云盘的存储（`s3pan*.jcloud.sjtu.edu.cn`，兼容 S3 的 Ceph RGW）接受 S3 的分块复制
（UploadPartCopy）：在预签名的分块上传请求上加 `x-amz-copy-source`，服务端就从已有对象复制这一段。实测的限制：

- 只在原文件所在的存储服务器和这次上传会话分到的服务器相同时有效（有 s3pan、s3pan2、s3pan4 等几台，互相独立；
  一个文件固定在一台上，上传会话随机分配）。J-AIDE 最多开 6 次上传会话去碰同一台，没碰到就把没改的分块
  从云端读到内存再上传（不经本地磁盘，网络流量和以前一样）。
- 服务端忽略 `x-amz-copy-source-if-match`，不能靠它校验版本。存储对象每次上传都是新的、写入后不再变化，所以
  J-AIDE 在复制前确认文件当前对应的对象的 ETag 正是修改所基于的版本，再从这个对象复制。
- 这不是公开文档里的接口，学校随时可能关掉；关掉后自动退回「从云端读再上传」，结果不受影响。

在盘内复制文件（资源管理器里复制粘贴、`Copy-Item`、`copy`）：Windows 没有能交给 WinFsp 文件系统的「复制」请求，
复制程序总是读源文件、写新文件，所以源文件仍要下载一遍。但不用再上传：panfs 认出这是一次复制，上传时改为让
J-AIDE 调云盘自己的复制接口（`remote/copy`）。认定的条件：

- 同一个进程开着源文件读的时候新建了目标文件（只读打开的、已同步的云端文件才算源）；
- 写进目标的每个字节都与源文件同一位置相同，写满整个文件、大小相同。写入顺序不限（复制程序的重叠 I/O 和系统缓存
  的延迟写都会打乱顺序）；写入时源文件正忙（复制程序正在读下一段）的部分在上传前再比对；
- 源文件在云端仍是读到的那一版（J-AIDE 复制前确认）。

任何一条不满足（内容改过、源文件在云端变了、源文件的数据已不在缓存里）都照常上传，结果不受影响。复制的回复丢失时
（超时、断网）panfs 稍后重试复制而不是改为上传，免得撞上已经复制好的文件生成冲突副本。实测 40 MB：`Copy-Item`
和资源管理器的复制引擎都只下载 40 MB，云端复制一次请求约 0.1 秒，没有上传（以前还要再上传 40 MB）。目标文件在
复制完成前照样先写在本地缓存里，完成后立即删除。

其余设计：读按 1 MiB 块按需下载并缓存；写先落到本地稀疏缓存文件，最后一个句柄关闭后延迟上传（一直开着的文件在
30 秒没有写入后上传）。没传完的文件记在本地日志里，进程退出或崩溃后下次启动续传。

本地缓存占用：

- 每个文件一个缓存文件，是**稀疏文件**：资源管理器里「大小」显示整个文件的大小，「占用空间」只有真正下载或写入过的块。
  从 1 GiB 的文件里读 4 处 4 KiB，实际占 4 MiB。
- 上传完的文件立即删掉本地副本（还开着的话在关闭时删）；下载来的数据在文件 60 秒没被打开或读取后删除
  （`--cache-idle-ms`），卸载时删掉全部已同步的缓存。另有 4 GiB 的容量上限兜底（`--cache-limit-mb`），超出时先淘汰
  最近最少使用的、没有打开的文件。
- 还没上传完的数据必须留在本地，不受上限约束：拷进来 20 GB 就要先占 20 GB，传完后才计入上限、可以淘汰。
  改已有文件只需要改到的分块在本地（见上）。

## 文件操作语义

| 操作 | 行为 |
|---|---|
| 部分读取 | 只下载涉及的块；顺序读会预读；读到一半发现云端内容已变，返回错误而不是混合两个版本 |
| 新建文件 | 只建在本地，关闭后上传（不会先传一个 0 字节文件）；大于 4 MB 且按顺序写的边写边传，写入跟着上传的速度走，关闭时等上传完成（见「数据怎么流动」） |
| 新建文件夹 | 同步在云端创建，重名返回「已存在」 |
| 大文件夹 | 先显示第一页（200 项），其余页在后台并行获取（同时 4 页），陆续通知 Windows，打开着的资源管理器窗口随之更新（变化很多时 Windows 合并成「重新读取文件夹」）。还没取到的名字不当作不存在：按名字打开、新建、改名会等列表取完 |
| 覆盖 / 截断 | 本地截断并标脏，不下载旧内容 |
| 局部写入 | 只下载被部分覆盖的块；上传时只补齐有改动的 4 MB 分块，其余由存储服务端从原文件复制（做不到时由 J-AIDE 从云端中转） |
| 盘内复制 | 认出是复制后由云端复制，不上传；源文件仍要读一遍（见「数据怎么流动」） |
| 改大小 | 只动本地缓存；截断后再扩展的部分保证是 0 |
| 改时间 / 属性 | 云端存不了。修改时间、只读 / 隐藏 / 系统 / 存档属性和预分配大小在本次挂载内保持（只读会阻止写入和删除），卸载后丢失 |
| 刷盘 | 数据写入本地日志，崩溃或退出后下次挂载继续上传；上传本身是异步的 |
| 删除 | 文件夹非空时拒绝（删除前强制向云端确认，`FILE_DELETE_ON_CLOSE` 同样检查）；删除进云盘回收站；没上传过的文件不产生任何请求 |
| 重命名 / 移动 | 支持覆盖已有文件（包括仍被内存映射的文件）；不允许覆盖文件夹；仅大小写不同的改名可用 |
| 安全保存 | 「写临时文件 → 改名覆盖原文件」的序列只上传最终文件，临时文件名不会出现在云端 |
| 冲突 | 上传前比对云端版本（ETag）；被别人改过则不覆盖，把本地版本另存为「xxx (冲突副本 时间).ext」。冲突副本必须完整：如果只改了大文件的一部分、没改的部分不在本地，而原来那一版已被别人覆盖，就不生成副本（绝不上传有空洞的文件），本地改动保留并报告 |
| 断网 / 需要重新登录 | 已列过的目录继续用缓存的列表（照常打开已缓存的文件、新建文件排队上传），几秒后再向云端确认；删除前的确认不走缓存 |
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
g++ -std=c++20 -pthread -O1 -g -fsanitize=address,undefined \
  src/core/*.cpp src/rpc/jsonrpc.cpp src/host/host_backend.cpp tests/vfs_tests.cpp -o vfs_tests && ./vfs_tests
g++ -std=c++20 -pthread -O1 -g -fsanitize=address,undefined \
  src/rpc/jsonrpc.cpp tests/rpc_tests.cpp -o rpc_tests && ./rpc_tests
```

`vfs_tests` 把每个用例跑两遍：直接用内存后端（`mem/…`），以及经 `HostBackend` + 假宿主（`host/…`，走真实的
JSON-RPC 消息、缓存文件交接、`upload/commit` 和 `$/cancelRequest`）。`PANFS_TEST_VIA=mem|host` 只跑一种，
`PANFS_TEST=<名字>` 只跑一个用例。

## 运行

`panfs.exe` 由宿主进程启动，通过 stdin/stdout 上的 JSON-RPC 2.0 控制（见下节）。命令行只放进程级配置：

```
panfs.exe --cache-dir D:\cache    # 云端操作交给宿主（remote/* 请求）
panfs.exe --mem                   # 内存演示后端，不需要宿主应答，用来验证 WinFsp 这一层
```

其余参数见 `panfs.exe --help`（缓存上限、目录缓存时间、并行上传数等）。挂载点、卷标、只读、本地 / 网络磁盘在 `mount` 请求里指定。

`panfs.exe --list-drives` 输出可用于挂载的盘符后退出（`{"free":["G:",…],"used":["C:",…],"globalMount":false}`；记住但当前未连接的网络盘也算占用；
`globalMount` 见下），宿主用它让用户选盘符，不需要先挂载。

挂载为网络磁盘（`network: true`）时，Windows 把它当成网络驱动器：资源管理器、搜索索引和多数软件不会主动扫描它
（不预读缩略图、不建索引）。实测与本地磁盘方式一样快，也可以用 UNC 路径 `\\sjtu-pan\pan` 访问。

**以管理员身份运行的程序看不到盘符**：普通方式创建的盘符只属于挂载它的登录会话，而 UAC 提升后的程序（安装包大多
要求管理员权限）运行在另一个会话里，在那里 J: 不存在，安装包就「打不开」（实测：提升后的 `cmd` 报「系统找不到指定的路径」）。
`mount` 带 `global: true` 时改由 Windows 挂载管理器创建盘符（WinFsp 的 `\\.\X:` 写法），所有会话都能看到，
提升后的程序可以照常读取和运行盘上的文件。

- 普通用户这样做需要 WinFsp 的注册表设置 `HKLM\SOFTWARE\WinFsp` 下的 `MountUseMountmgrFromFSD=1`（32 位视图，
  `reg add HKLM\SOFTWARE\WinFsp /v MountUseMountmgrFromFSD /t REG_DWORD /d 1 /f /reg:32`），只需管理员设置一次；
  `--list-drives` 的 `globalMount` 表示是否已设置。WinFsp 说明此设置「不建议普遍使用」：设置后任何 WinFsp 文件系统
  都能不经管理员创建全局盘符，所以宿主应让用户自己选择打开。
- 全局盘符这台电脑上的所有用户都看得到，所以此时盘上的访问权限只给当前用户和 SYSTEM（平时是所有人完全控制）。
- 只支持本地磁盘方式：挂载管理器不接受网络文件系统（返回 `0xC000000D`）。
- 不满足条件时照常挂载为当前会话的盘符，回复里 `global: false` 并给出 `globalError`。

## 与宿主的协议

[JSON-RPC 2.0](https://www.jsonrpc.org/specification)，每行一条消息（与 LSP、MCP 的 stdio 传输相同的思路，但不带 `Content-Length` 头）。
stdin 是宿主到 panfs，stdout 是 panfs 到宿主，stderr 只有非结构化的诊断信息。不支持批量请求。当前协议版本为 `2`。

连接是**双向**的：宿主请求 panfs 挂载、卸载；panfs 请求宿主执行云端操作（`remote/*`）。两边都可以有多个
请求同时进行，回复按 `id` 对应、不保证顺序。

### 文件内容不走消息通道

`remote/read` 和 `remote/upload` 只传路径、偏移和长度；数据经 panfs 的缓存文件交接：

- `remote/read`：宿主把云端 `[offset, offset+length)` 直接写进 `file`（panfs 的缓存文件）的同一偏移，回复写入的字节数。
- `remote/upload`：宿主从 `file` 读取 `size` 字节上传。数据全部读完、正式确认上传之前，宿主必须先请求
  `upload/commit`，panfs 回答 `commit: false` 表示上传期间文件被改过，宿主放弃这次上传（panfs 稍后重传）。
  所以云端不会出现新旧混合的版本。

panfs 以共享读写方式打开缓存文件，并保证交接期间不改动被读的块；文件被改写前会先作废进行中的上传。

为什么这样做：三种做法都实现了，在挂载盘上跑同一组负载比较（分支 `exp/transports`；J-AIDE 的
`scripts/pan-transport-bench`）。云端换成内存假云盘，瓶颈只剩数据通道加上 panfs 和 WinFsp；1 GiB 文件，3 轮中位数：

| 数据通道 | 冷缓存顺序读 | 冷随机读 4 KiB（p50 / p90） | 上传 | 16 KiB 小文件 | 顺序读 1 GiB 的 CPU（两进程合计） |
|---|---|---|---|---|---|
| 缓存文件交接（现在） | 382 MB/s | 2.6 / 3.7 ms | 1106 MB/s | 2.35 ms/个 | 1.7 s |
| 本地 HTTP 网关（宿主提供，WinHTTP 客户端） | 146 MB/s | 16.2 / 31.9 ms | 199 MB/s | 2.53 ms/个 | 3.1 s |
| NAPI（panfs 作为 Node 原生模块，原生 pwrite / pread） | 353 MB/s | 2.6 / 3.5 ms | 869 MB/s | 2.51 ms/个 | 1.8 s |

在真实云盘上（64 MB 文件）同样：缓存文件交接 55 MB/s、随机读 29 ms；HTTP 网关 33 MB/s、76 ms；NAPI 54 MB/s、38 ms。

- HTTP 的瓶颈不只是客户端实现：绕开 panfs 直接测网关，1 MiB 的 GET 用 WinHTTP 要 16.7 ms，换成调大接收缓冲区的
  原生 socket 也要 5.7 ms，而缓存文件交接下一次完整的随机读（客户端 → WinFsp → panfs → 宿主写缓存 → 返回）
  只要 2.6 ms。本机 TCP 单连接在 130~250 MB/s，取决于缓冲区；文件交接只是一次内存拷贝。HTTP 还要额外的端口和鉴权。
- NAPI 与文件交接持平：数据本来就不走进程间通道，控制消息的开销相对 WinFsp 和磁盘可以忽略；原生读写是同步的、
  占 JS 主线程，上传反而比 Node fs 的线程池并行读慢。它的代价是 panfs 或 WinFsp 回调出问题会直接带走 J-AIDE 主进程，
  并且 J-AIDE 的构建要加入原生模块。（N-API 本身 ABI 稳定，不需要随 Electron 版本重编。）
- 早期只测传输本身的数据（256 MiB）：stdin/stdout JSONL + base64 47 / 81 MiB/s，panfs 侧解码占 4.7 s CPU；
  本机 HTTP 182 / 204 MiB/s；缓存文件交接约 3000 / 3800 MiB/s。

所以控制消息继续走 stdin/stdout 的 JSON-RPC，文件数据走缓存文件。真实使用中瓶颈在网络（云盘单连接约 50~90 MB/s），
继续提速要在云端访问上下功夫，见「性能」。

### 一次典型的会话

```jsonc
→ {"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":2,"clientInfo":{"name":"j-aide"}}}
← {"jsonrpc":"2.0","id":1,"result":{"protocolVersion":2,"serverInfo":{"name":"panfs","version":"0.4.0"},"capabilities":{"winfsp":true,"backend":"host"}}}
→ {"jsonrpc":"2.0","id":2,"method":"mount","params":{"mountPoint":"Z:"}}
← {"jsonrpc":"2.0","id":1,"method":"remote/quota","params":{}}
→ {"jsonrpc":"2.0","id":1,"result":{"total":1099511627776,"used":139673149440}}
← {"jsonrpc":"2.0","id":2,"result":{"mountPoint":"Z:"}}
← {"jsonrpc":"2.0","id":2,"method":"remote/list","params":{"path":"/"}}
→ {"jsonrpc":"2.0","id":2,"result":{"entries":[{"name":"报告.docx","isDir":false,"size":18342,"ctimeMs":1794500000000,"mtimeMs":1794500000000,"version":"etag:9b2c…"}]}}
← {"jsonrpc":"2.0","id":3,"method":"remote/read","params":{"path":"/报告.docx","version":"etag:9b2c…","offset":0,"length":18342,"file":"C:\\…\\cache\\data\\1dd7…-3.bin"}}
→ {"jsonrpc":"2.0","id":3,"result":{"bytes":18342}}
← {"jsonrpc":"2.0","id":7,"method":"remote/upload","params":{"path":"/报告.docx","size":18501,"file":"C:\\…\\1dd7…-3.bin","uploadId":"u4","ifVersion":"etag:9b2c…"}}
→ {"jsonrpc":"2.0","id":5,"method":"upload/commit","params":{"uploadId":"u4"}}
← {"jsonrpc":"2.0","id":5,"result":{"commit":true}}
→ {"jsonrpc":"2.0","id":7,"result":{"name":"报告.docx","isDir":false,"size":18501,"mtimeMs":1794500360000,"version":"etag:41fa…"}}
← {"jsonrpc":"2.0","method":"upload/done","params":{"path":"/报告.docx","durationMs":312,"pendingUploads":0}}
→ {"jsonrpc":"2.0","id":9,"method":"shutdown","params":{"flushTimeoutMs":15000}}
← {"jsonrpc":"2.0","id":9,"result":{"pendingUploads":0}}
```

（`→` 宿主发出，`←` panfs 发出；两个方向的 `id` 各自编号。）

### 请求：宿主 → panfs

| 方法 | 参数 | 结果 | 说明 |
|---|---|---|---|
| `initialize` | `protocolVersion`（必填）、`clientInfo`、`capabilities.uploadReuse.partSize`（宿主能复用没改动的上传分块时给出分块大小，须是 1 MiB 的整数倍）、`capabilities.uploadStream.partSize`（宿主能边写边传时给出分块大小，同样要求） | `protocolVersion`、`serverInfo`、`capabilities.winfsp`、`capabilities.backend`（`host` / `memory`）、`capabilities.uploadReuse`、`capabilities.uploadStream` | 必须是第一条请求；之前的其他请求返回 `-32002` |
| `mount` | `mountPoint`（如 `"Z:"`，缺省取第一个空闲盘符）、`volumeLabel`、`readOnly`、`network`（挂载为网络磁盘，UNC 名 `\\sjtu-pan\pan`）、`global`（全局盘符，以管理员身份运行的程序也能访问，见「运行」） | `mountPoint`、`global`（是否真的是全局盘符）、`globalError`（要求了但没做到的原因） | 同一时间只能挂载一个 |
| `status` | — | `mounted`、`mountPoint`、`pendingUploads` | |
| `refresh` | — | `{}` | 丢弃目录缓存，并立即重试正在退避的失败上传（例如用户刚重新登录） |
| `upload/commit` | `uploadId` | `commit` | 见上文；只在 `remote/upload` 进行中有意义，未知的 `uploadId` 回答 `false` |
| `unmount` | `flushTimeoutMs` | `pendingUploads` | 先停止读写，再最多等这么久让待上传文件传完；没传完的留在日志里 |
| `shutdown` | `flushTimeoutMs` | `pendingUploads` | 卸载（如已挂载）后回复，然后进程退出 |

`mount`、`unmount`、`shutdown` 依次在单独的线程里执行，等待上传期间仍可以处理 `status` 和 `remote/*` 的回复。

通知 `exit`（不带 `id`）和关闭 stdin 效果相同：立即卸载、不等上传，然后退出，盘符不会在宿主退出后残留。

### 请求：panfs → 宿主

路径都以 `/` 开头，相对云盘个人空间根目录。

| 方法 | 参数 | 结果 |
|---|---|---|
| `remote/list` | `path`；`page`（可选，从 1 开始） | `entries`：`name`、`isDir`、`size`、`ctimeMs`、`mtimeMs`、`version`（内容版本，如 ETag；变化即内容变了）。带 `page` 时只回这一页，并给出 `more`（后面还有页）和 `total`（总条目数，可选）；panfs 先要第 1 页，其余页并行要。不分页的宿主忽略 `page`、一次回答全部即可 |
| `remote/read` | `path`、`version`、`offset`、`length`、`file` | `bytes`：写进 `file` 的字节数；少于 `length` 视为云端文件已变 |
| `remote/upload` | `path`、`size`、`file`、`uploadId`，`ifAbsent`（云端已存在则视为冲突）或 `ifVersion`（云端版本必须是它）；`reuse`：`[offset, length]` 列表，这些区间与云端 `ifVersion` 那一版完全相同、缓存文件里可能没有，宿主应在服务端复制或自行从云端读取（只在声明了 `uploadReuse` 时出现，区间按分块对齐） | 新对象的条目（同 `entries` 元素） |
| `remote/copy` | `from`、`fromVersion`、`to`，`ifAbsent` 或 `ifVersion`（同 `remote/upload`，针对 `to`） | 目标的条目。云端复制文件：`from` 必须仍是 `fromVersion`，否则 `Conflict`；`to` 已经是 `from` 的这一版时视为成功（上次复制的回复丢失）。宿主不支持时回复 `-32601`，panfs 改为上传 |
| `remote/streamOpen` | `path`、`file`（缓存文件）、`sizeHint`（预计大小，文件还可能变大），`ifAbsent` 或 `ifVersion` | `streamId`。开始边写边传（只在声明了 `uploadStream` 时出现） |
| `remote/streamPart` | `streamId`、`part`（从 1 开始）、`offset`、`length` | `{}`：已上传。宿主从 `file` 读这一段；除最后一块外都是 `partSize` 字节；可并发到达 |
| `remote/streamFinish` | `streamId`、`size` | 新对象的条目：已传的块组成 `size` 字节的文件（按 open 时的条件） |
| `remote/streamAbort` | `streamId` | `{}`：放弃，丢掉已传的块（复制被取消、被改名、写入乱序等；之后改为整个上传） |
| `remote/mkdir` | `path` | 新文件夹的条目 |
| `remote/remove` | `path`、`isDir` | `{}`；进回收站 |
| `remote/move` | `from`、`to`、`isDir`、`overwrite` | `{}`；包括仅大小写不同的改名 |
| `remote/quota` | — | `total`、`used`（字节） |

失败时回复 `-32000`，`error.data.reason` 是下列状态名之一，panfs 据此映射成 Windows 错误码并决定是否重试：
`NotFound`、`PathNotFound`（父文件夹不存在）、`Exists`、`NotEmpty`、`AccessDenied`、`AuthRequired`（需要重新登录）、
`QuotaExceeded`、`Conflict`（云端版本不符）、`Network`、`Timeout`、`Busy`、`InvalidName`、`IsDirectory`、
`NotDirectory`、`Cancelled`、`IoError`、`DiskFull`、`InvalidParameter`、`Unknown`。
`Network`、`Timeout`、`Busy`、`AuthRequired`、`Unknown` 视为暂时性故障：上传退避重试，目录列表沿用缓存。

panfs 不再需要结果时（文件在上传中被改写或删除、卸载）会发 `$/cancelRequest {"id": …}`（与 LSP 相同）。
宿主应中止这个请求并回复 `-32800`；即使不中止，`upload/commit` 也会拒绝提交。宿主超时未回复时 panfs 按 `Timeout`
处理（列目录等 60 秒、读 120 秒、上传 120 秒加每 256 KiB 一秒）；宿主断开时所有进行中的请求按 `Network` 失败。

### 通知：panfs → 宿主

| 方法 | 参数 |
|---|---|
| `upload/queued`、`upload/started`、`upload/done`、`upload/failed` | `path`、`pendingUploads`；`started` 带 `size`，`done` 带 `durationMs`，`failed` 带 `reason`（会自动重试） |
| `upload/copied` | `path`、`from`：这个文件由云端从 `from` 复制，没有上传（随后照常有 `upload/done`） |
| `file/conflict` | `path`、`savedAs`：云端已被修改，本地版本另存为冲突副本 |
| `file/deleteFailed` | `path`、`reason`：删除无法同步到云端，条目会重新出现 |
| `journal/recovered`、`journal/recoverFailed` | `path`（`reason`）：上次未传完的文件继续上传 / 无法恢复（数据保留在缓存目录） |
| `log` | `level`、`message`、`path` |

所有通知的 `pendingUploads` 都是当时的准确值，宿主不需要自己计数。

### 错误（panfs 的回复）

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

panfs 不接触任何凭据。

### 宿主须知

- 不要在回答 panfs 的同一线程里同步访问挂载盘（例如在 Node 主线程里 `readFileSync('Z:\\…')`）：panfs 在等宿主的
  回复，会互相等待直到超时。异步 I/O 可以，但 Node 的 libuv 线程池默认只有 4 个线程，宿主自己同时对挂载盘发起
  4 个以上的慢操作时，处理 `remote/read` 所需的文件写入会排队，直到超时。
- 列目录、读、上传可以并发到达；`remote/read` 里大的范围宜拆开并行下载（J-AIDE 按 4 MiB 拆、每次最多 4 段）。

## 性能

在校外网络通过真实交大云盘测得（2026-11，单台 Windows 11 机器，云端访问由 J-AIDE 的 `pan-cloud-api.ts` 完成；
直接调用接口单连接下载约 60 MB/s，4 连接约 95 MB/s）：

| 场景 | 最初 | panfs 自己访问云盘（0.3） | 宿主访问云盘（0.4） | 做法 |
|---|---|---|---|---|
| 上传单个 64 MB 文件 | 12.5 MB/s | 32~48 MB/s | 32~41 MB/s | 每个文件 4 个分块并行上传（服务端单连接上传约 17 MB/s）；全局同时最多 8 个分块 |
| 上传 40 个 16 KB 文件 | 165 ms/个 | 21 ms/个 | 22 ms/个 | 6 个文件并行上传；直接使用启动分块上传时返回的上传地址，每个文件少一次请求 |
| 冷缓存顺序读 64 MB | 49 MB/s | 64~66 MB/s | 48~54 MB/s | 连续读取时预读窗口按 2、4、8、16 MB 翻倍；宿主把大的范围拆成 4 MiB 并行下载 |
| 冷缓存随机读 4 KB | 20 ms | 20 ms | 中位数 27 ms | 只取所在的 1 MB 块；宿主复用到存储服务器的连接 |
| 拷进 100 MB 文件（CopyFileEx） | — | 复制 0.18 s「完成」，5.7 s 后才在云端 | 复制 1.9 s，返回时已在云端 | 边写边传，复制跟着上传走；省掉关闭后 2 秒的等待 |
| 列出有 1000 个文件的文件夹 | — | 约 0.5 s 后一次显示全部 | 0.19 s 显示前 200 项，0.35 s 全部 | 第一页先返回，其余 4 页并行取（以前逐页串行，文件越多差得越多） |

数字受网络波动影响较大（同一测试前后两次可差 30%）。宿主侧要注意：

- 读完整个响应再结束请求。提前中断会关闭连接，下一块就要重新握手（每次读多 25 ms 以上）。
- 存储请求不要走 axios 默认读取的 `HTTPS_PROXY` 等环境变量：经它的隧道每个请求都新建连接，随机读从约 27 ms 变成
  45 ms 以上，小文件上传从 22 ms/个变成 34 ms/个。J-AIDE 的存储客户端因此设了 `proxy: false`，代理只按 J-AIDE 的设置。

`--upload-workers` 可调整并行上传的文件数。`upload/done` 通知的 `durationMs` 是实际上传耗时。

## 测试

| 层次 | 方式 | 结果 |
|---|---|---|
| 语义层 | `native/tests/vfs_tests.cpp`，内存后端 + 故障注入；Linux 下跑 ASan/UBSan/TSan，Windows 下 MSVC | 全部通过 |
| 协议 | `native/tests/rpc_tests.cpp`（双向分发、取消、断开）；J-AIDE 的 `pnpm test:pan-mount`：连接与 `remote/*` 处理的单元测试，以及对真实 panfs.exe 的端到端测试（`--mem`，和以内存云盘作宿主走完整的文件交接） | 全部通过 |
| WinFsp 挂载 | `scripts/smoke-test.ps1 -Drive J:`，对 `panfs.exe --mem` 挂载的盘做 37 项读写、覆盖、截断、改名、安全保存、删除、共享模式、大目录检查；PowerShell 5.1 和 7 各跑一遍 | 37/37 |
| WinFsp 挂载 | WinFsp 官方 [winfsp-tests](https://github.com/winfsp/winfsp/releases) 2.1，`--external --resilient`，每个用例单独进程 | 56/78，其余 22 项见下 |
| 真实云盘 | 以 J-AIDE 的 `pan-cloud-api.ts` 作宿主：冒烟测试 | 37/37 |
| 真实云盘 | 同上，上传路径：每步等上传完成后绕过挂载盘直接调接口校验。覆盖中文名、空文件、9 MB 分块上传、局部修改后重传、改名 / 仅大小写改名 / 移动 / 文件夹改名、安全保存、云端被删时生成冲突副本、凭据失效期间照常新建文件且重新登录后立即补传、Office 锁文件不上传、开着的文件空闲后上传、删除，以及结束时本地日志为空 | 28/28 |
| 真实云盘 | 局部修改大文件：40 MB 文件中间改 10 字节，只下载 4 MB，服务端复制 9 块、上传 1 块；强制关闭服务端复制时改为中转 9 块；两种情况云端内容都与预期的 SHA-256 一致 | 通过 |
| 真实云盘 | 边写边传：用 CopyFileEx 拷进 100 MB 文件，1.9 s 返回，进度随上传前进，返回时云端内容的 SHA-256 与源文件一致，没有整文件上传；在 40 MB 处取消，本地和云端都没有残留、上传任务已取消 | 通过 |
| 真实云盘 | 大文件夹：冷缓存列出 1000 个文件的文件夹，0.19 s 返回前 200 项，0.35 s 全部可见；按名字找最后一个文件成功 | 通过 |
| 真实云盘 | 盘内复制：冷缓存的 40 MB 文件分别用 `Copy-Item`（CopyFileEx）和资源管理器的复制引擎（Shell `CopyHere`）复制，各一次云端复制请求（约 0.1 秒）、没有上传，云端内容与源文件的 SHA-256 一致 | 通过 |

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
- 不支持硬链接、符号链接 / 重解析点、备用数据流、ACL（固定为所有人完全控制；全局盘符时只给当前用户和 SYSTEM）。
- 以管理员身份运行的程序默认看不到盘符（见「运行」）：用全局盘符，或先把安装包复制到本地再运行。
- 修改时间和文件属性只在本次挂载内保持。
- 同一文件的并发读写是串行的。
- 大文件夹分页取的过程中如果有增删（本机或别处），页的边界会移动，可能漏掉一项：这时不删除任何条目，1 秒后再列一次补上。
- 写入中途（还没关闭或刷盘）进程崩溃，这部分改动会丢失。

## 尚未验证

- 资源管理器和 Office 的交互使用：目前只用脚本和测试套件验证过。
- 在 J-AIDE 界面里登录后点「挂载到本地」的完整流程（云端代码已在 Electron 之外、以同样的 J-AIDE 模块验证过），
  以及长时间运行。

## 许可证

GPL-3.0。WinFsp 以 GPLv3 发布并带有开源软件例外条款，本项目作为开源软件链接其导入库。
`native/third_party/nlohmann/json.hpp` 为 MIT 许可证。
