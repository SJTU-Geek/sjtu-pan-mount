# sjtu-pan-mount

把交大云盘（pan.sjtu.edu.cn）挂载成 Windows 本地盘符，在资源管理器和任意软件里直接读写。

基于 [WinFsp](https://winfsp.dev)：本仓库只有用户态程序 `panfs.exe`，不含内核驱动（驱动由 WinFsp 提供）。
它作为 [J-AIDE](https://github.com/SJTU-Geek/J-AIDE) 的子模块（`packages/sjtu-pan-mount`）使用，也可以单独运行。

> 状态：语义层有单元测试覆盖；WinFsp 挂载和真实云盘接口尚未做端到端验证，见文末「尚未验证」。

## 结构

```
native/
  src/core/     可移植的语义层：目录缓存、按块读缓存、本地写缓存、上传队列（Linux 上也能编译和测试）
  src/smh/      云盘后端（腾讯 SMH 接口，WinHTTP）
  src/winfsp/   WinFsp 原生接口（FSP_FILE_SYSTEM_INTERFACE）适配
  src/main.cpp  panfs.exe：参数解析 + 与宿主的 JSON 行协议
  tests/        语义层测试（内存后端，带故障注入）
scripts/        构建脚本
```

云盘只支持整文件上传和 Range 下载，所以设计是：读按 1 MiB 块按需下载并缓存；写先落到本地稀疏缓存文件，
最后一个句柄关闭后延迟上传；改已有文件的一部分时只下载被部分覆盖的块，上传前再补齐其余块。

## 文件操作语义

| 操作 | 行为 |
|---|---|
| 部分读取 | 只下载涉及的块；顺序读会预读；读到一半发现云端内容已变，返回错误而不是混合两个版本 |
| 新建文件 | 只建在本地，关闭后上传（不会先传一个 0 字节文件） |
| 新建文件夹 | 同步在云端创建，重名返回「已存在」 |
| 覆盖 / 截断 | 本地截断并标脏，不下载旧内容 |
| 局部写入 | 只下载被部分覆盖的块；上传前补齐未改动的块 |
| 改大小 | 只动本地缓存；截断后再扩展的部分保证是 0 |
| 改时间 / 属性 | 云端不支持，本次挂载内记住并返回成功（否则很多复制工具会失败） |
| 刷盘 | 数据写入本地日志，崩溃或退出后下次挂载继续上传；上传本身是异步的 |
| 删除 | 文件夹非空时拒绝（删除前强制向云端确认）；删除进云盘回收站；没上传过的文件不产生任何请求 |
| 重命名 / 移动 | 支持覆盖已有文件；不允许覆盖文件夹；仅大小写不同的改名可用 |
| 安全保存 | 「写临时文件 → 改名覆盖原文件」的序列只上传最终文件，临时文件名不会出现在云端 |
| 冲突 | 上传前比对云端版本；被别人改过则不覆盖，把本地版本另存为「xxx (冲突副本 时间).ext」 |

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

```
panfs.exe --mem --mount P:        # 内存演示盘，不需要账号，用来验证 WinFsp 这一层
panfs.exe --mount P:              # 真实云盘，凭据通过 stdin 传入
```

其余参数见 `panfs.exe --help`（缓存目录与上限、目录缓存时间、只读挂载等）。

### 与宿主的协议（每行一个 JSON）

stdin 命令：

```json
{"cmd":"credentials","accessToken":"…","libraryId":"…","spaceId":"…","userToken":"…"}
{"cmd":"status"}
{"cmd":"refresh"}
{"cmd":"unmount","flushTimeoutMs":15000}
```

stdout 事件：`mounted`、`unmounted`、`status`、`authRequired`、`uploadQueued`、`uploadStart`、`uploadDone`、
`uploadFailed`、`conflict`、`deleteFailed`、`recovered`、`recoverFailed`、`error`、`log`。

- 凭据只走 stdin，不出现在命令行和日志里。登录由宿主完成；`authRequired` 表示凭据被拒，宿主应重新下发。
- stdin 关闭即卸载并退出，盘符不会在宿主退出后残留。
- 卸载时没传完的文件留在缓存目录的日志里，下次启动自动续传。

## 已知限制

- 文件名大小写不敏感的比较只处理了 ASCII。
- 云端文件名里 Windows 不允许的字符（`: * ? " < > |` 等）显示为 Unicode 私有区字符。
- 不支持硬链接、符号链接、备用数据流、ACL。
- 同一文件的并发读写是串行的；上传是单线程的。
- 写入中途（还没关闭或刷盘）进程崩溃，这部分改动会丢失。

## 尚未验证

- WinFsp 挂载后的实际行为（资源管理器、Office、`winfsp-tests`）：开发环境未安装 WinFsp。
- 真实云盘接口：没有用账号跑过。重点要确认的是凭据过期时的错误码、Range 下载返回的校验头
  （`x-cos-hash-crc64ecma` 是否与列表里的 `crc64` 一致；不一致时可用 `--no-read-verify` 关闭校验）。

## 许可证

GPL-3.0。WinFsp 以 GPLv3 发布并带有开源软件例外条款，本项目作为开源软件链接其导入库。
`native/third_party/nlohmann/json.hpp` 为 MIT 许可证。
