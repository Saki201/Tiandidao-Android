# 天地道 · Android 兼容工程

在 Android 上运行《天地道》的原始 E32 ARM 程序。游戏逻辑、脚本、地图绘制和混音由原程序执行，适配层负责显示、触控、计时、文件访问和音频输出。

这是开发验证版，包名为 `org.tiandidao.android`。目标设备需支持 32 位 ARM 应用（`armeabi-v7a`），最低 Android 5.0。仅支持 64 位应用的设备无法直接安装。

## 从源码构建

源码包包含 SDL3、着色器和对应许可说明。请自行准备原始游戏包和下方列出的测试后端文件。仓库不含游戏程序、资源、存档、签名密钥或可安装 APK。

1. 在 Windows 上安装 Python 3.11、JDK 17、Android SDK Platform 35、Build Tools 35.0.0 和 NDK r23c。设置 `JAVA_HOME`、`ANDROID_SDK_ROOT` 和 `ANDROID_NDK_HOME`。
2. 将原始安装包放到项目根目录，命名为 `app.sisx`。在该目录执行以下命令。

   ```powershell
   python -X utf8 tools/extract_game.py
   python -X utf8 tools/e32_unpack.py extracted/sis/sys/bin/HellStrikerII.exe --output analysis/e32
   ```

3. 当前打包流程还会装入 Hebdomad 测试后端。默认查找相邻目录 `../7Days-AN/Hebdomad-android/assets/engine.arm`。如果文件放在别处，在下列命令后追加 `--engine '实际路径\engine.arm'`。

   ```powershell
   python -X utf8 android/build.py --build-tools 35.0.0
   ```

4. 构建完成后，在 `android/build/Tiandidao-compat-probe.apk` 取安装包。首次构建会创建开发密钥 `android/build/development-key.p12`。保留原密钥才能覆盖安装同签名版本，清理缓存时请保留这个文件。

## 当前验证范围

- 已验证主菜单、蜀山派剧情、演武堂部分教学、魂使存档和冷启动读档。尚未验证完整通关。
- 支持虚拟摇杆、可编辑 T9 键、双键组合和独立按键大小。首次升级会将原配置的第 3 档音量调到第 6 档，之后尊重玩家设置。
- 原版 320×240、高清和 2× 超采样可在设置中切换，重启生效。高分辨率模式的速度取决于设备。
- 默认沿用原地图采样。追加 `--world-sampling-experiment` 可构建精细采样实验包，该模式在模拟器上有明显性能损失。

## 工程导航

| 路径 | 用途 |
| --- | --- |
| [android](android/README.zh-CN.md) | 构建选项、触控、音频和启动诊断 |
| [android/native](android/native) | E32 加载、文件系统、音频和渲染适配 |
| [tools](tools) | 解包、输入测试与原生回放工具 |
| [toolchain](toolchain) | 可选的模拟器准备和启动脚本 |
| [存档验证](analysis/e32_files/save-workflow.zh-CN.md) | 原版双文件存档及读档流程 |

运行 `tools/run_e32_probe.py` 前，复制 `toolchain/environment.example.json` 为 `toolchain/environment.json` 并填入本机路径。普通 APK 构建无需模拟器、离线回放工具链或该配置。历史报告引用的截图、设备日志和本地分析目录未随源码打包。
