# 天地道安卓兼容性探测工程

本工程默认直接加载用户提供的《天地道》原始 E32 ARM 程序，保留原游戏逻辑、资源解析、脚本、软件渲染和 PCM 混音，通过 Android 平台适配层提供窗口、触控、文件系统、时钟和音频设备。当前构建目标为支持 32 位 ARM 应用的 Android 5.0 及以上系统。

同一平台无关核心已在原生 ARM 执行中验证主菜单、蜀山派剧情、角色属性、四方向移动、进入演武堂、师父交互和轻攻击出招。Android 7 ARM 系统模拟器已实测原版中文 3D 画面、触控对话与属性页、非零 PCM 播放流和同进程后台恢复。Android API 30 模拟器已通过正常魂使交互创建成对存档、移动人物、冷启动并经原主菜单载入，核对场景、人物坐标、游戏时长与世界状态恢复，详细范围见上级 `analysis/e32_files/save-workflow.zh-CN.md`。原 ARM 完整教学已验证四连击、聚气、衔接攻击、第五式命中、六次格挡和滚动动作，四角教学仅部分通过。APK 仍标记为兼容性探测版本。

## 构建

当前机器已用 NDK r23c、Android SDK build-tools 35.0.0、android-35 和 JDK 17 完成构建。

```powershell
python build.py --sdk 'C:\Program Files (x86)\Android\android-sdk' --ndk 'C:\Program Files (x86)\Android\AndroidNDK\android-ndk-r23c' --jdk 'D:\jdk'
```

也可通过 `ANDROID_SDK_ROOT`、`ANDROID_NDK_HOME` 和 `JAVA_HOME` 提供路径。构建目录和工具临时文件均位于工程的 `build` 目录。

所用 NDK r23c 的 ARM compiler-rt 累计浮点异常实现由 `native/e32_fp_mode.cpp` 作项目内兼容修正。构建脚本通过 `--wrap=__fe_raise_inexact` 接入，读取 FPSCR 后仅设置 IXC 位 `0x10`，保留已有异常标志、舍入方式和其他控制位。正式包需核对最终 `dadd` 的调用目标确实为该 wrapper。

输出为 `build/Tiandidao-compat-probe.apk`，应用包名为 `org.tiandidao.android`。构建脚本执行对齐、开发签名及 APK 签名校验。开发签名私钥位于本机 `build/development-key.p12`。

默认资源来源为上级目录 `extracted/sis/system/apps/HellStrikerII/res.spk`，E32 程序来源为 `analysis/e32/HellStrikerII.uncompressed.exe`。`--resources` 和 `--e32-engine` 可分别指定经过验证的资源包和原始解压 E32 程序。

工程另保留 Hebdomad 兼容性探测后端，`--engine` 仅指定该后端的 ARMv7 程序。两作脚本指令已有语义差异，当前游戏主线使用原 E32 后端。

## 画面、输入与音频

游戏默认使用原版 320×240 画布。进入“设置 → 内部渲染分辨率”可以选择原版、高清或 2× 超采样，所选模式在重新启动游戏后生效。“当前画布信息”显示正在使用的源帧尺寸。三档均以 4:3 比例居中显示。

高清模式按屏幕内的 4:3 画面区渲染。2× 超采样将场景的宽和高各加倍，再由 SDL 将相邻的 2×2 像素采样回画面区。例如 960×540 的横屏输出，高清使用 720×540 源帧，2× 使用 1440×1080 源帧。菜单、属性页和对白沿用原版 320×240 布局坐标并按同一比例绘制。

平台层保留原软件渲染，将原程序旋转输出的 32 位像素缓冲按实际方向还原。高分辨率按画布尺寸扩展扫描线、边缘桶和地图跨度池，并修正长边的倒数计算范围。运行时逐帧检查原帧缓冲和扩容区域的保护字节。

原平台键位初始化会选择 T9 键位模式。原数字和符号键按原键码发送，其中 `5` 执行轻击、`0` 执行防御、`#` 执行菜单交互、`8` 执行重击。方向键和 WASD 映射原方向键，M 和 F1 为左软键，Esc、F2 和系统返回为右软键，F4 保留中心键。另提供独立的轻击/确认、防御、重击、菜单和软键快捷按钮。

可在游戏画面的“设置”入口打开“虚拟按键调节”，逐个添加或删除 T9 数字、符号、方向、软键和动作快捷键，也可以一次添加完整 12 键 T9。进入布局编辑后可以拖动按键和摇杆，使用编辑栏切换删除模式或完成。设置入口会保留，摇杆可单独显示或隐藏。每个按钮的位置独立保存，重复添加同一码键也能分开放置。旧版自定义按键位置、摇杆位置、大小和透明度会在首次加载时迁移保留。

“单个按键大小”按按钮的独立 ID 调整半径，范围为 20 至 60 个布局单位，另外叠加全局大小比例。“添加按键”中的“自定义双键组合”允许选择两个不同的原键，一次触摸同时按下两键，抬手同时释放。同一原键被多个按钮持有时，最后一个持有者释放后才松键。布局版本 2 会保存每个按钮的双键映射、半径和归一化位置。打开设置与编辑添加菜单时先释放输入，等当前触控手势结束后再打开对话框，取消手势会放弃弹窗。

触控桥每次以一个批次提交全部扫描码边沿，按帧读取完整状态。最多缓存 4 个状态，快速点按会保留一次完整按下状态，连续纯释放会合并，高频输入超过缓存时追上最新状态。取消、切后台和失焦会清理触控输入。输入层定向检查见 `../tools/touch_input_state_test.cpp` 和 `../tools/TouchControlsLogicTest.java`，设备界面与持久化证据见 `../analysis/runtime/controls-render-validation`，设置弹窗修复对照见 `../analysis/runtime/controls-settings-anr-retest`。

原 PCM 混音保持 16000 Hz、单声道、S16LE，每 25 毫秒生成 400 个采样，通过真实 SDL 音频流提交设备。音频设备打开或消费失败会返回明确错误。进入后台会释放按键并暂停音频，恢复时重置计时。

首次启动新版时，启动器将原配置的第 3 档音量改为第 6 档，并保留配置中的其他字段。原先使用其他档位时保持原设置。迁移只执行一次，之后在游戏内调节的音量会继续由原游戏保存。

## 数据与启动诊断

每次构建都会按实际文件生成 `assets/game-files.json`，记录打包资源长度、SHA-256 和保留策略。清单包含 `res.spk`、`engine.e32`、`engine.arm`、`config.sdt` 和 `HellStrikerII.bin`。前三项按版本校验更新，后两项首次复制后保留应用内修改。所有新复制文件均在校验完成后原子替换，其他存档文件由原游戏管理。

应用私有目录下的 `launch.args` 每行对应一个参数，空行和以 `#` 开头的行被忽略，参数直接传入启动器。默认后端为 `--backend e32`，当前仅接受后端选择参数。开发诊断可写入下列内容切换为 Hebdomad 探测后端，其后才可追加该后端已有的 `--day`、`--room` 等选项。

```text
--backend
hebdomad
```

诊断文件为 `port-log.txt`、`engine-output.txt` 和 `engine-errors.txt`。原生平台日志标签为 `Tiandidao`。`E32_VIDEO_CONFIG` 记录源帧、采样目标及屏幕输出尺寸，`E32_FRAME` 按宿主真实时间记录累计帧数和区间帧率，`E32_INPUT` 记录实际原键的按下与松开，`E32_AUDIO_SDL` 记录真实 PCM 的非零样本、峰值、能量和设备队列。私有目录存在 `capture-audio.flag` 时，额外抓取最多 15 秒的 `audio-s16le.pcm`，格式为 16000 Hz、单声道、S16LE。保留探测后端的资源映射诊断使用 `TD_RESOURCE` 和 `TD_RESOURCE_MISSING`。

## 来源

平台无关运行核心位于 `native/e32_game.cpp`，SDL 入口位于 `native/e32_android.cpp`。E32 加载器、文件系统和音频适配分别位于 `native/e32_loader.cpp`、`native/e32_files.cpp` 和 `native/e32_audio.cpp`。保留探测后端的兼容层位于 `native/tiandidao_compat.cpp`。原始游戏输入保留在上级目录，SDL3 等第三方许可和说明位于 `third_party`。
