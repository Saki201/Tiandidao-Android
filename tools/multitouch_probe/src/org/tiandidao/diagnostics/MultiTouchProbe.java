package org.tiandidao.diagnostics;

import android.os.Build;
import android.os.SystemClock;
import android.view.InputDevice;
import android.view.InputEvent;
import android.view.MotionEvent;

import java.lang.reflect.Method;

/** 由 adb shell 的 app_process 运行，通过系统输入分发真实的双触点事件。 */
public final class MultiTouchProbe {
    private static final int WAIT_FOR_FINISH = 2;
    private static final long MOVE_INTERVAL_MS = 16;

    private final Object inputManager;
    private final Method injectInputEvent;
    private final MotionEvent.PointerProperties[] properties;
    private final MotionEvent.PointerCoords[] coordinates;
    private long downTime;
    private long lastEventTime;
    private int activePointers;
    private int injectedEvents;
    private int moveEvents;
    private boolean stopping;

    private MultiTouchProbe(float x1, float y1, float x2, float y2) throws Exception {
        Class<?> managerClass = Class.forName("android.hardware.input.InputManager");
        Method getInstance = managerClass.getDeclaredMethod("getInstance");
        getInstance.setAccessible(true);
        inputManager = getInstance.invoke(null);
        injectInputEvent = managerClass.getDeclaredMethod(
            "injectInputEvent", InputEvent.class, int.class);
        injectInputEvent.setAccessible(true);

        properties = new MotionEvent.PointerProperties[2];
        coordinates = new MotionEvent.PointerCoords[2];
        for (int index = 0; index < 2; index++) {
            properties[index] = new MotionEvent.PointerProperties();
            properties[index].id = index;
            properties[index].toolType = MotionEvent.TOOL_TYPE_FINGER;
            coordinates[index] = new MotionEvent.PointerCoords();
            coordinates[index].size = 1.0f;
            coordinates[index].touchMajor = 10.0f;
            coordinates[index].touchMinor = 10.0f;
        }
        coordinates[0].x = x1;
        coordinates[0].y = y1;
        coordinates[1].x = x2;
        coordinates[1].y = y2;
    }

    private void sendEvent(int action, int pointerCount) throws Exception {
        int masked = action & MotionEvent.ACTION_MASK;
        int released = action >> MotionEvent.ACTION_POINTER_INDEX_SHIFT;
        for (int index = 0; index < pointerCount; index++) {
            boolean up = masked == MotionEvent.ACTION_CANCEL
                || masked == MotionEvent.ACTION_UP
                || (masked == MotionEvent.ACTION_POINTER_UP && index == released);
            coordinates[index].pressure = up ? 0.0f : 1.0f;
        }
        long eventTime = Math.max(SystemClock.uptimeMillis(), lastEventTime);
        MotionEvent event = MotionEvent.obtain(
            downTime, eventTime, action, pointerCount, properties, coordinates,
            0, 0, 1.0f, 1.0f, 0, 0, InputDevice.SOURCE_TOUCHSCREEN, 0);
        try {
            Object accepted = injectInputEvent.invoke(inputManager, event, WAIT_FOR_FINISH);
            if (!Boolean.TRUE.equals(accepted)) {
                throw new IllegalStateException("系统拒绝注入 "
                    + MotionEvent.actionToString(action) + "，触点数=" + pointerCount);
            }
            lastEventTime = eventTime;
            injectedEvents++;
            if (masked == MotionEvent.ACTION_MOVE) {
                moveEvents++;
            } else {
                System.out.println("已注入 " + MotionEvent.actionToString(action)
                    + "，触点数=" + pointerCount + "，eventTime=" + eventTime);
            }
        } finally {
            event.recycle();
        }
    }

    private synchronized void dispatch(int action, int pointerCount, int remaining) throws Exception {
        if (stopping) {
            throw new InterruptedException("已请求取消双触点手势");
        }
        // 注入失败也可能已经投递部分事件，先记下可能存在的触点供 CANCEL 清理。
        activePointers = Math.max(activePointers, pointerCount);
        sendEvent(action, pointerCount);
        activePointers = remaining;
    }

    private synchronized boolean cancel(String reason) {
        stopping = true;
        if (activePointers == 0) {
            return true;
        }
        System.err.println("正在取消未释放触点，原因=" + reason + "，触点数=" + activePointers);
        try {
            sendEvent(MotionEvent.ACTION_CANCEL, activePointers);
            activePointers = 0;
            return true;
        } catch (Throwable failure) {
            System.err.println("CANCEL 注入失败，触点释放状态待检查");
            failure.printStackTrace(System.err);
            return false;
        }
    }

    private void run(long durationMs) throws Exception {
        downTime = SystemClock.uptimeMillis();
        lastEventTime = downTime;
        dispatch(MotionEvent.ACTION_DOWN, 1, 1);
        dispatch(MotionEvent.ACTION_POINTER_DOWN
            | (1 << MotionEvent.ACTION_POINTER_INDEX_SHIFT), 2, 2);
        long holdStart = SystemClock.uptimeMillis();
        long end = holdStart + durationMs;
        // 两个坐标持续存在于同一个 MOVE 中，应用能同时看到防御键和摇杆触点。
        do {
            dispatch(MotionEvent.ACTION_MOVE, 2, 2);
            long remaining = end - SystemClock.uptimeMillis();
            if (remaining <= 0) {
                break;
            }
            Thread.sleep(Math.min(MOVE_INTERVAL_MS, remaining));
        } while (true);
        dispatch(MotionEvent.ACTION_POINTER_UP
            | (1 << MotionEvent.ACTION_POINTER_INDEX_SHIFT), 2, 1);
        dispatch(MotionEvent.ACTION_UP, 1, 0);
        System.out.println("双触点完成，实际保持毫秒=" + (SystemClock.uptimeMillis() - holdStart)
            + "，MOVE数=" + moveEvents + "，总事件数=" + injectedEvents);
    }

    private static float coordinate(String value) {
        float parsed = Float.parseFloat(value);
        if (Float.isNaN(parsed) || Float.isInfinite(parsed) || parsed < 0) {
            throw new IllegalArgumentException("坐标必须是有限的非负数");
        }
        return parsed;
    }

    public static void main(String[] arguments) {
        MultiTouchProbe probe = null;
        int status = 0;
        try {
            if (arguments.length != 5) {
                throw new IllegalArgumentException(
                    "用法 MultiTouchProbe x1 y1 x2 y2 durationMs，持续时间范围0到10000毫秒");
            }
            float x1 = coordinate(arguments[0]);
            float y1 = coordinate(arguments[1]);
            float x2 = coordinate(arguments[2]);
            float y2 = coordinate(arguments[3]);
            long durationMs = Long.parseLong(arguments[4]);
            if (durationMs < 0 || durationMs > 10000) {
                throw new IllegalArgumentException("持续时间范围为0到10000毫秒");
            }
            if (Build.VERSION.SDK_INT < 30) {
                throw new IllegalStateException("此诊断工具要求Android API30或更高版本");
            }
            probe = new MultiTouchProbe(x1, y1, x2, y2);
            final MultiTouchProbe cleanup = probe;
            Runtime.getRuntime().addShutdownHook(new Thread(new Runnable() {
                @Override
                public void run() {
                    cleanup.cancel("进程退出");
                }
            }, "双触点释放"));
            System.out.println("开始真实双触点，坐标1=" + x1 + "," + y1
                + "，坐标2=" + x2 + "," + y2 + "，持续毫秒=" + durationMs);
            probe.run(durationMs);
        } catch (Throwable failure) {
            status = 1;
            failure.printStackTrace(System.err);
        } finally {
            if (probe != null && !probe.cancel("正常结束或异常清理")) {
                status = 2;
            }
        }
        System.exit(status);
    }
}
