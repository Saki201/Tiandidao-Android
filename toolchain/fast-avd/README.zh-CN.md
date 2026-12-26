# 快速 Android ARMv7 桥接测试设备

2026 年 11 月 20 日准备，专用序列号 `emulator-5572`。设备基于官方 Android 11 Google APIs x86_64 r16 镜像和 Emulator 37.3.10，启动使用 WHPX 和宿主 NVIDIA GPU。

## 启动和实际配置

```powershell
python I:\sevennight\天地道\toolchain\launch_fast_emulator.py
```

AVD 名为 `Tiandidao_API30_x86_64_Bridge`，全部系统镜像、可写数据、缓存和日志位于当前目录。脚本请求 1024 MB，当前模拟器实际将内存提升为 2048 MB。分辨率 960×540，双核，音频输出启用。设备已运行，重复启动前脚本会检查端口占用。

官方组件完成校验和解压后，可以清理 `downloads/` 中的安装压缩包。准备脚本根据 `packages.json` 和已解压组件离线复用现有安装。启动脚本禁用快速启动快照及其磁盘内存映射，避免每次启动即分配约 2 GiB 的 `ram.img`。可写磁盘仍保存在 `homes/`，用于保留应用数据和存档。

实际检查结果如下。

| 项目 | 设备值 |
| --- | --- |
| Android | 11 / API 30 |
| ABI | x86_64,x86,arm64-v8a,armeabi-v7a,armeabi |
| 32 位 ABI | x86,armeabi-v7a,armeabi |
| Native bridge | libndk_translation.so |
| 桥接初始化版本 | 0.2.2 / armv7l |
| arm ISA 映射 | x86 |
| arm64 ISA 映射 | x86_64 |
| bridge exec | ro.enable.native.bridge.exec=1 |
| 32 位 bridge 大小 | 2293844 字节 |
| 32 位 bridge BuildId | f4a12f5fb73388e407c9dd736c9a4224 |
| AudioFlinger | PRIMARY PCM16 / 44100 Hz，输出状态 0 |
| 宿主 GLES | NVIDIA GeForce RTX 4060 Laptop GPU |

完整证据见 `run/guest-properties.json`、`run/accel-check.log`、`run/emulator.stdout.log`、`run/surfaceflinger.log` 和 `run/audioflinger.log`。

## 原 E32 游戏实际探测

稳定包快照为 `probes/Tiandidao-e32-0762a87c.apk`，SHA256 为 `0762a87cd994673182101073affcf5c43f9460b9ac5076854c9e31fdfa478484`。

标准入口 `org.tiandidao.android/.LauncherActivity` 成功执行到默认 E32 后端的 `GAME_INIT result=0`、`GAME_STARTED` 和首个 `VIDEO_OUTPUT`。SDL 使用 AAudio 接通 16000 Hz 单声道原始混音器到设备 44100 Hz 双声道输出。首帧随后触发 SIGFPE，原始日志保存在 `run/game-logcat.log` 与 `run/game-port-log.txt`。

2026 年 11 月 20 日 21 点 55 分的独立诊断确认 NDK r23c compiler-rt 的软浮点 double 加法会意外启用 FPSCR 的 IXE 位。此为历史首测结果，修复后的持续运行结果见下节。

## 正式修复包持续运行

正式修复 APK 的 SHA256 为 `7e17889c6ae8f0b20b57d342ed2585723e0882781c127d27caaa4707bac2f5ed`，快照位于 `game-verification/e32-fp-fixed-running/game.apk`。项目通过 `e32_fp_mode.cpp` 和 `--wrap=__fe_raise_inexact` 使软浮点 helper 只累计 IXC。

2026 年 11 月 20 日的实际启动使用默认 E32 后端，进程 PID 为 7692。初次持续采样耗时约 37.609 秒，E32 帧计数达到 544。SurfaceFlinger 收集到 561 个独立 present 时间戳，覆盖 33.4961045 秒，帧率为 16.71836 FPS。2026 年 11 月 20 日 22 点 18 分 48 秒交接前，真实 E32 帧计数达到 2856，最近两秒日志为 16.77 FPS。

采样画面为游戏启动时的声音确认框，帧率对应此场景。后续 3D 场景、剧情和存档交由主代理继续验证。交接时进程保持运行，最新状态保存在 `game-verification/e32-fp-fixed-running/handoff.json`，截图为同目录 `screen.png`，连续采样报告为 `report.json`，最终游戏日志为 `port-log-final.txt`。

复现脚本 `verify_e32_game.py` 会校验指定 APK 的 SHA256 后保存快照，安装到 5572 并通过正常 Launcher 入口启动，收集连续 E32 帧日志、SurfaceFlinger 时间戳、AudioFlinger 状态与分时截图。示例命令如下。

```powershell
python I:\sevennight\天地道\toolchain\fast-avd\verify_e32_game.py --apk I:\sevennight\天地道\android\build\Tiandidao-compat-probe.apk --sha256 7e17889c6ae8f0b20b57d342ed2585723e0882781c127d27caaa4707bac2f5ed --name 任一未使用的证据名 --seconds 35
```

## 独立浮点诊断

诊断代码和构建产物位于 `probes/fp-probe`，独立包名为 `org.tiandidao.bridgeprobe`。编译命令如下。

```powershell
python I:\sevennight\天地道\toolchain\fast-avd\probes\fp-probe\build.py
python I:\sevennight\天地道\toolchain\fast-avd\probes\fp-probe\run.py --name 任一未使用的证据名
```

`run.py` 固定使用 `emulator-5572`，每个模式启动新的诊断包进程。每次运行保存完整 logcat、应用退出信号、FPSCR、异常使能位、累计异常标志及输入输出的原始位模式。

首份可复现证据位于 `probes/fp-probe/runs/original-compiler-rt/report.json`。对应诊断 APK 的 SHA256 为 `06aea760f904f76efbd3c51fccc183de505cfcd83560c10f79bb8bc0f4afd69e`。

| 探测 | PID | 结果 |
| --- | --- | --- |
| 普通编译产生的 VDIV | 6637 | 1/3 输出 3eaaaaab |
| 静态 ARM VDIV | 6637 | 1/3 输出 3eaaaaab |
| 静态 Thumb VDIV | 6637 | 1/3 输出 3eaaaaab |
| mmap RW→RX 动态 ARM VDIV | 6637 | 20 字节函数，输出 3eaaaaab |
| mmap RW→RX 动态 Thumb VDIV | 6637 | 18 字节函数，输出 3eaaaaab |
| 显式 __aeabi_dadd 后的 Thumb VDIV | 6687 | SIGFPE / FPE_FLTRES / signal 8 |

baseline 全部探测中，FPSCR 为 `60000010`，异常 enable 掩码值为零。独立 dadd 进程输入 `3ff0000000000000` 和 `3c90000000000000`，输出 `3ff0000000000000`，FPSCR 随即从 `60000010` 变为 `60001010`，enable 掩码为 `00001000`。后续首个 Thumb VDIV 在 bridge 偏移 `0x1ffb1b` 崩溃，调用栈包含 `CallIntrinsic`、`VDIV` 与 `TranslateThumbInsn`，与游戏崩溃地址一致。

诊断记录通过 `VMRS` 读取 FPSCR。初始诊断版本没有 `VMSR` 写入、异常屏蔽修改或信号处理器。软浮点计算来自与游戏一致的 NDK r23c 内置运行库。该独立证据已交 E32 loader 和应用构建代理，用于修复运行库 helper 的异常标志写入。

正式修前与修后对照详见 `probes/fp-probe/README.zh-CN.md`。修后四模式全部 `failures=0`，清累计标志后的 FPSCR 从 `60000000` 正确变为 `60000010`。预置 toward-zero、FZ、DN、IOE 和已有 DZC 时，FPSCR 从 `63c00102` 变为 `63c00112`，仅新增 IXC。五类静态与动态 ARM/Thumb VDIV 均给出对应舍入方式的正确结果。
