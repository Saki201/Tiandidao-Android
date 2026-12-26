# ARM 浮点桥接修复对照

测试设备为官方 Android 11 x86_64 Google APIs 镜像，使用系统内置 `libndk_translation.so` 0.2.2，序列号 `emulator-5572`。

独立包名为 `org.tiandidao.bridgeprobe`。探测以整数位模式记录浮点输入输出和 FPSCR，修前与修后使用相同探测源码。修后额外编译项目内 `android/native/e32_fp_mode.cpp`，并添加 `-Wl,--wrap=__fe_raise_inexact`。

## 实际结果

| 模式 | 修前 FPSCR | 修后 FPSCR | 结果 |
| --- | --- | --- | --- |
| 普通 dadd | 60000010 → 60001010 | 60000010 → 60000010 | 计算结果均为 1.0，修后连续五类 VDIV 成功 |
| 清累计异常标志后的 dadd | 60000000 → 60001000 | 60000000 → 60000010 | 修后仅新增 IXC |
| 指定控制状态后的 dadd | 63c00102 → 63c01102 | 63c00102 → 63c00112 | 修后保留 IOE、DZC、toward-zero、FZ、DN，仅新增 IXC |

输入分别为 `3ff0000000000000` 和 `3c90000000000000`，即 `1.0 + 2^-54`。double 输出均为 `3ff0000000000000`。

五类 VDIV 包括普通编译函数、静态 ARM、静态 Thumb、mmap RW→RX 动态 ARM 和 mmap RW→RX 动态 Thumb。修后全部正确，默认舍入方式的 `1/3` 输出 `3eaaaaab`，toward-zero 输出 `3eaaaaaa`。修前的三个 dadd 模式均在后续 VDIV 处触发 `SIGFPE/FPE_FLTRES`，bridge 故障偏移均为 `0x1ffb1b`。

控制状态对照预置了非零 IOE 异常使能位，修后保持 `00000100`，IXE 始终为零。诊断以完整 FPSCR 的 `after == before | 0x10` 为判定条件，全部修后模式 `failures=0`。结束前恢复的是独立诊断进程的原始测试状态。

## 证据

- 修前完整报告位于 `runs/before-fix-expanded-complete/report.json`，APK SHA256 为 `4b3f07169ec953ee1b77336ea6fe8550ddb3cc5077a82b507d137e58998c37fd`。
- 修后完整报告位于 `runs/after-fix-expanded/report.json`，APK SHA256 为 `bde9a7caad01b96c96cbdf1a490a3c341974f03b5526633b6ac63b88c588d42f`。
- 每份报告同目录均保存实际安装的 APK 快照与四模式完整 logcat。

## 复现

在工程根目录执行以下命令。`--name` 使用尚未存在的目录名。

```powershell
python 天地道/toolchain/fast-avd/probes/fp-probe/build.py
python 天地道/toolchain/fast-avd/probes/fp-probe/run.py --name before-new --modes baseline dadd dadd-cleared dadd-controls
python 天地道/toolchain/fast-avd/probes/fp-probe/build.py --fixed-fp-source 天地道/android/native/e32_fp_mode.cpp
python 天地道/toolchain/fast-avd/probes/fp-probe/run.py --apk 天地道/toolchain/fast-avd/probes/fp-probe/build-fixed/arm-fp-probe.apk --name after-new --modes baseline dadd dadd-cleared dadd-controls
```
