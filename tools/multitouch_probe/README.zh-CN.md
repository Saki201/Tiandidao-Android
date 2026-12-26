# 真实双触点输入诊断

此工具通过 `adb shell` 的 `app_process` 调用系统 `InputManager.injectInputEvent`。两个手指使用稳定的 pointer id 0 和 1，事件按 `DOWN → POINTER_DOWN → MOVE持续 → POINTER_UP → UP` 分发到当前前台应用的真实 Java 触控界面。

五个参数依次为 `x1 y1 x2 y2 durationMs`。坐标使用主显示屏的实际像素位置。持续时间允许 0 到 10000 毫秒，保持期间约每 16 毫秒提交包含两个触点的 MOVE。第二个触点先抬起，然后抬起第一个触点。0 毫秒仍提交一次双触点 MOVE。

所有注入均采用 `WAIT_FOR_FINISH` 并检查返回值。异常及进程正常退出时，对可能未释放的触点尝试发送 `ACTION_CANCEL`。退出码 0 表示所有常规事件成功，1 表示执行异常，2 表示取消注入失败且释放状态需要检查。事件对象始终回收。

## 本机编译

```powershell
python I:\sevennight\天地道\tools\multitouch_probe\build.py
```

产物为 `build/tiandidao-multitouch.jar`，包含 API30 最低版本的 `classes.dex`。工具以 SDK35 的公开 MotionEvent 类型编译，通过反射访问系统隐藏注入接口，运行要求 Android API30+ 的 adb shell 或 root 权限。

## 推送与运行

以下命令由设备当前负责人在适当时机执行。示例按 960×540 默认布局，同时按住防御与摇杆上方向 8 秒。

```powershell
$adb = 'C:\Program Files (x86)\Android\android-sdk\platform-tools\adb.exe'
& $adb -s emulator-5572 push 'I:\sevennight\天地道\tools\multitouch_probe\build\tiandidao-multitouch.jar' /data/local/tmp/tiandidao-multitouch.jar
& $adb -s emulator-5572 shell 'CLASSPATH=/data/local/tmp/tiandidao-multitouch.jar app_process /system/bin org.tiandidao.diagnostics.MultiTouchProbe 900 320 120 360 8000'
```

本轮仅在 Windows 本机执行 javac 和 D8 编译。构建记录及 SHA256 位于 `build/build-report.json`，设备输入验证由设备负责人执行。
