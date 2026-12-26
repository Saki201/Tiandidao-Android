package org.tiandidao.android;

import java.util.Arrays;
import java.util.Collections;
import java.util.HashSet;
import java.util.Set;

public final class TouchControlsLogicTest {
    private static void require(boolean condition, String message) {
        if (!condition) throw new AssertionError(message);
    }

    private static Set<Integer> scans(Integer... values) {
        return new HashSet<>(Arrays.asList(values));
    }

    public static void main(String[] args) {
        TouchControls.Button combo = new TouchControls.Button("combo", 30, 31, "1+2", 31, 0, 0, 0);
        TouchControls.Button single = new TouchControls.Button("single", 31, "2", 31, 0, 0, 0);
        Set<Integer> bothHeld = TouchControls.collectButtonScans(Arrays.asList(combo, single));
        require(bothHeld.equals(scans(30, 31)), "组合键和普通键应合并同码");

        Set<Integer> singleHeld = TouchControls.collectButtonScans(Collections.singletonList(single));
        TouchControls.KeyChanges firstRelease = TouchControls.changesBetween(bothHeld, singleHeld);
        require(firstRelease.pressed.isEmpty(), "释放组合键不应新增按下");
        require(firstRelease.released.equals(scans(30)), "共享的第二键应持续按住");

        TouchControls.KeyChanges lastRelease = TouchControls.changesBetween(singleHeld, Collections.<Integer>emptySet());
        require(lastRelease.released.equals(scans(31)), "最后拥有者释放后才应抬起第二键");

        Set<Integer> duplicateHeld = TouchControls.collectButtonScans(Arrays.asList(combo, combo));
        require(duplicateHeld.equals(scans(30, 31)), "多指持有同一个组合不能重复码");
        TouchControls.KeyChanges unchanged = TouchControls.changesBetween(bothHeld, duplicateHeld);
        require(unchanged.pressed.isEmpty() && unchanged.released.isEmpty(), "拥有者变化但同码集合不变时不应产生边沿");

        System.out.println("通过 Java 组合键与共享扫描码聚合检查");
    }
}
