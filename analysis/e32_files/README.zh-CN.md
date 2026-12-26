# 原版 E32 文件兼容层

实现位于 `android/native/e32_files.cpp` 与 `e32_files.h`。

## 接口

- `e32_set_file_root(path)` 打开现有游戏私有数据目录并返回成功状态，切换时关闭旧会话与文件。
- `e32_file_symbol(library, ordinal, context)` 返回已实现的 efsrv 导出或 AVKON 路径导出地址，未知导出返回零，由 E32 装载器继续显式诊断。
- `e32_close_file_handle(object)` 供 euser `RHandleBase::Close` 关闭本模块的 RFs 会话。未识别对象返回 false。
- `e32_reset_files()` 在游戏停止后关闭所有文件和根目录句柄。

## 已实现的导出

| DLL | ordinal | 方法 |
|---|---|---|
| efsrv | 65 | RFs::Delete |
| efsrv | 66 | RFs::Rename |
| efsrv | 68 | RFs::Connect |
| efsrv | 93 | RFile::Open |
| efsrv | 96 | RFile::Flush |
| efsrv | 99 | RFile::Write(TDesC8 const&, int) |
| efsrv | 105 | RFile::Create |
| efsrv | 108 | RFile::Replace |
| efsrv | 257 | RFile::Read(TDes8&, int) const |
| efsrv | 263 | RFile::Seek |
| efsrv | 264 | RFile::Size |
| efsrv | 267 | RFile::Modified |
| efsrv | 300 | RFile::Close |
| efsrv | 390 | RFs::Close |
| avkon | 14 | CompleteWithAppPath(TDes16&) |

前 13 项对应本原程序实际导入的全部 efsrv 方法，390 为额外提供的同类会话关闭入口。euser `RHandleBase::Close` 由装载器转发本模块的会话关闭接口。

## ABI 与真实行为

RFile 继承的 RSubSessionBase 为 4 字节 iSession 加 4 字节 iSubSessionHandle。实现只写这两个已确认成员，宿主文件描述符及共享状态存放于侧表。RFs 只写 RHandleBase 的 4 字节句柄。宿主文件身份使用完整的 64 位设备号和 inode，保留 Android ARM32 `stat` 返回值。

描述符类型取头部高 4 位，长度取低 28 位。支持 EBufC、EPtrC、EPtr、EBuf 和 EBufCPtr。TDes8 的可写缓冲区和容量按类型读取。更新 EBufCPtr 长度时同步底层 HBufC 头。文件名按 TDesC16 的 UTF-16 内容解码，支持代理对并拒绝不完整代理对。

Read 会更新实际读取长度，读到 EOF 返回成功及零长度。负数长度、容量溢出、坏句柄分别返回对应错误码。Create 使用禁止覆盖的新建，Replace 允许创建或截断，实际访问为可写。Write、Flush、Size、Modified 均访问宿主文件，mtime 按 Symbian 官方年零历法转换为 UTC 微秒值。

Seek 使用 Symbian 枚举 1、2、3，分别对应文件头、当前位置和文件尾。ESeekAddress 需要 ROM XIP，本后端显式返回不支持。相对当前位置和文件尾的越界按官方说明限制到文件范围。

共享模式支持 Exclusive、ReadersOnly、Any 和 ReadersOrWriters，并检查同一 inode 的冲突。删除或重命名打开文件返回 InUse。会话关闭会释放其全部文件，旧文件句柄随后返回 BadHandle。

## 路径挂载

原游戏 `C:\system\apps\HellStrikerII\` 前缀及驱动器映射到显式设置的私有根目录。现有文件按 ASCII 大小写不敏感匹配，覆盖本包全部实际资源路径。目录遍历使用独立目录文件描述符，拒绝符号链接和越过根目录的父路径。`res.spk` 始终禁止写入、替换、删除及重命名。

AVKON14 从虚拟安装目录 `C:\sys\bin\` 补齐缺失 drive/path，目标目录来自本 SIS 的 EXE 安装位置，C 盘为宿主的虚拟盘映射。原 C100C 机器码保留其取 drive 并拼接旧数据目录的处理。输入描述符容量不足或路径类型超出已确认范围时返回错误，原内容保留。当前支持裸文件名、带 drive 的裸文件名、根路径和完整绝对路径。

Rename 优先使用 `renameat2(RENAME_NOREPLACE)`，旧内核采用私有根目录及本模块互斥锁范围内的目标检查与 `renameat`。回退路径的禁止覆盖保证涵盖通过本兼容层发起的并发操作，宿主若另行直接写同一目录，应使用同一同步边界。

当前 EFileStreamText、异步操作和额外 mode 位显式返回不支持。原 C0CFC 实测 `rb` 使用 mode 0，`wb` 使用 mode 0x200 加 Replace，Connect 使用 -1，这些实际路径已经覆盖。

## 验证

NDK r23c 使用 ARMv7、API21、C++17、`-Wall -Wextra -Werror` 严格编译及静态链接通过。`file_probe.cpp` 在便携 qemu-arm 和 Android 7/API24 真 ARM 指令设备 `emulator-5570` 上均完成 163 次检查，零失败。

覆盖真实 25,798,283 字节资源包读取、五种文件名描述符、可写 EBuf/TPtr/HBufCPtr、EOF、容量边界、坏句柄、Seek 枚举与限制、创建/替换/写回、Flush、mtime 与宿主 stat 的精确对照、重命名目标冲突、删除、共享冲突、会话释放、根目录越界拒绝及资源包保护。记录在 `probe-result.json` 和 `probe-*.log`。原资源包与测试副本 SHA-256 均保持一致。

AVKON14 在上述文件探针之后加入，已经通过同一目标的严格语法编译，实际初始化由主代理的原 GameEngine 探针验证。

2026 年 11 月 20 日，Android `emulator-5572` 另行通过正常 NEW GAME、演武堂合法跳过教学、蜀山山门魂使新建槽位 1、方向输入移动、应用停止后新进程启动、原主菜单 LOAD GAME 载入和再次魂使交互。保存与读回后的实际文件逐字节相同，世界字段为 `[1,7033,7101,610]`，10000 字节世界块与主档字节及新进程内存摘要完全相同，人物 X、Z 精确恢复，Y 存在原更新逻辑的 6 个定点最小单位落地点微调。四份原始状态、实际文件和截图的独立复核重现全部 15 项通过比较。详细数值、SHA256、证据目录及采样范围见 `save-workflow.zh-CN.md`，综合记录见 `../runtime/e32-fast-normal-save-load/result.json`。此前 run4 的首场景诊断与受控位置设置继续单独标注。

## 官方依据

本目录 `official` 保存核对所用的原始源文件。

- `e32std.h` 的 RSubSessionBase 定义确认 iSession 与 iSubSessionHandle 顺序。
- `f32file.h` 确认 TFileMode、TSeek、RFile 和 RFs 签名。
- `des8.cpp`、`des16.cpp` 确认五种描述符的 Ptr 及 EBufCPtr 长度写回规则。
- `cl_file.cpp` 确认 Read、Write、Create、Replace、Seek、Flush 和 Modified 的同步语义。
- `us_time.cpp` 确认年零历法、1600 年前儒略闰年规则与 UTC 微秒转换。
- `AVKONU.def` 确认 ordinal14 的 `_Z19CompleteWithAppPathR6TDes16` 名称。
- `aknutils.cpp` 的 CompleteWithAppPath 实现确认从 AppFullName 的 DriveAndPath 调用 TParse::Set 补齐路径。

原 EXE 调用点见 `analysis/e32/file-wrappers.json` 与 `file-open-mode.json`，由 Symbian 引擎代理从当前 IDA 会话导出。
