package org.tiandidao.android;

import android.content.SharedPreferences;
import android.graphics.*;
import android.view.*;
import android.widget.Toast;
import java.util.*;
import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;
import org.libsdl.app.SDLActivity;

final class TouchControls extends View {
    private static final String LAYOUT_KEY = "layout_v2";
    private static final int LAYOUT_VERSION = 2;
    static final int MIN_BUTTON_RADIUS = 20;
    static final int MAX_BUTTON_RADIUS = 60;

    private static final class KeyChoice {
        final int scan;
        final String label;
        final String description;
        final int color;

        KeyChoice(int scan, String label, String description, int color) {
            this.scan = scan;
            this.label = label;
            this.description = description;
            this.color = color;
        }
    }

    // 原机数字、符号和方向键可单独摆放，动作键提供带名称的快捷方式。
    private static final KeyChoice[] KEY_CHOICES = {
        new KeyChoice(39, "0", "原机数字键 0", 0xff548dce),
        new KeyChoice(30, "1", "原机数字键 1", 0xff548dce),
        new KeyChoice(31, "2", "原机数字键 2", 0xff548dce),
        new KeyChoice(32, "3", "原机数字键 3", 0xff548dce),
        new KeyChoice(33, "4", "原机数字键 4", 0xff548dce),
        new KeyChoice(34, "5", "原机数字键 5", 0xff548dce),
        new KeyChoice(35, "6", "原机数字键 6", 0xff548dce),
        new KeyChoice(36, "7", "原机数字键 7", 0xff548dce),
        new KeyChoice(37, "8", "原机数字键 8", 0xff548dce),
        new KeyChoice(38, "9", "原机数字键 9", 0xff548dce),
        new KeyChoice(85, "*", "原机符号键 *", 0xff548dce),
        new KeyChoice(50, "#", "原机符号键 #", 0xff548dce),
        new KeyChoice(26, "↑", "方向键 上", 0xff548dce),
        new KeyChoice(22, "↓", "方向键 下", 0xff548dce),
        new KeyChoice(4, "←", "方向键 左", 0xff548dce),
        new KeyChoice(7, "→", "方向键 右", 0xff548dce),
        new KeyChoice(16, "左软键", "原机左软键", 0xff548dce),
        new KeyChoice(41, "右软键", "原机右软键", 0xff596a7c),
        new KeyChoice(61, "中心确定", "原机中心确定键", 0xff647c91),
        new KeyChoice(13, "轻击/确认", "动作键 轻击 / 对话确认", 0xff45b5a5),
        new KeyChoice(14, "防御", "动作键 防御（支持按住）", 0xffe49a43),
        new KeyChoice(8, "重击", "动作键 重击（支持按住）", 0xff548dce),
        new KeyChoice(43, "菜单", "动作键 菜单 / 交互", 0xff548dce)
    };

    static final class Button {
        final String id;
        final int scan;
        final int secondaryScan;
        final String label;
        float r;
        final int color;
        float x;
        float y;

        Button(String id, int scan, String label, float r, int color, float x, float y) {
            this(id, scan, -1, label, r, color, x, y);
        }

        Button(String id, int scan, int secondaryScan, String label, float r, int color, float x, float y) {
            this.id = id;
            this.scan = scan;
            this.secondaryScan = secondaryScan;
            this.label = label;
            this.r = r;
            this.color = color;
            this.x = x;
            this.y = y;
        }
    }

    // 纯集合逻辑独立于 Android 触控事件，便于验证同键多所有者的边沿释放。
    static final class KeyChanges {
        final Set<Integer> pressed;
        final Set<Integer> released;

        KeyChanges(Set<Integer> pressed, Set<Integer> released) {
            this.pressed = pressed;
            this.released = released;
        }
    }

    static Set<Integer> collectButtonScans(Iterable<Button> ownedButtons) {
        Set<Integer> scans = new HashSet<>();
        for (Button button : ownedButtons) {
            scans.add(button.scan);
            if (button.secondaryScan >= 0) scans.add(button.secondaryScan);
        }
        return scans;
    }

    static KeyChanges changesBetween(Set<Integer> heldScans, Set<Integer> requestedScans) {
        Set<Integer> pressed = new HashSet<>(requestedScans);
        pressed.removeAll(heldScans);
        Set<Integer> released = new HashSet<>(heldScans);
        released.removeAll(requestedScans);
        return new KeyChanges(pressed, released);
    }

    private final GameActivity activity;
    private final SharedPreferences prefs;
    private final ArrayList<Button> buttons = new ArrayList<>();
    private final Map<Integer, Button> owners = new HashMap<>();
    private final Set<Integer> held = new HashSet<>();
    private final Set<String> activeButtons = new HashSet<>();
    private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final RectF addArea = new RectF();
    private final RectF deleteArea = new RectF();
    private final RectF doneArea = new RectF();
    private Button settings;
    private float scale = 1;
    private float width = 960;
    private float height = 540;
    private float jx = 120;
    private float jy = 420;
    private float dx;
    private float dy;
    private float controlSize;
    private float opacity;
    private int joystick = -1;
    private boolean joystickVisible = true;
    private boolean layoutLoaded;
    private boolean editing;
    private boolean deleting;
    private boolean dragJoystick;
    private Button dragButton;
    private Runnable pendingDialog;
    private int dragPointer = -1;
    private float offsetX;
    private float offsetY;

    TouchControls(GameActivity activity) {
        super(activity);
        this.activity = activity;
        prefs = activity.getSharedPreferences("touch", 0);
        controlSize = bounded(prefs.getFloat("size", 1), .5f, 1.6f, 1);
        opacity = bounded(prefs.getFloat("opacity", .8f), .1f, 1, .8f);
        setFocusable(false);
        setContentDescription("可自定义的虚拟摇杆和游戏按键");
    }

    float controlSize() { return controlSize; }
    float controlOpacity() { return opacity; }
    boolean joystickVisible() { return joystickVisible; }
    boolean isEditing() { return editing; }

    void setControlSize(float value) {
        releaseAll();
        controlSize = bounded(value, .5f, 1.6f, 1);
        prefs.edit().putFloat("size", controlSize).apply();
        clampPositions();
        saveLayout();
        invalidate();
    }

    void setControlOpacity(float value) {
        opacity = bounded(value, .1f, 1, .8f);
        prefs.edit().putFloat("opacity", opacity).apply();
        invalidate();
    }

    void setJoystickVisible(boolean visible) {
        releaseAll();
        joystickVisible = visible;
        saveLayout();
        invalidate();
    }

    void editPositions() {
        releaseAll();
        editing = true;
        deleting = false;
        invalidate();
    }

    boolean finishEditing() {
        if (!editing) return false;
        releaseAll();
        editing = false;
        deleting = false;
        saveLayout();
        invalidate();
        return true;
    }

    void resetLayout() {
        releaseAll();
        editing = false;
        deleting = false;
        controlSize = 1;
        opacity = .8f;
        prefs.edit().putFloat("size", controlSize).putFloat("opacity", opacity).apply();
        createDefaults(false);
        clampPositions();
        saveLayout();
        invalidate();
    }

    private static float bounded(float value, float low, float high, float fallback) {
        if (Float.isNaN(value) || Float.isInfinite(value)) return fallback;
        return Math.max(low, Math.min(high, value));
    }

    private static float inside(float value, float radius, float edge) {
        if (edge <= radius * 2) return edge / 2;
        return Math.max(radius, Math.min(edge - radius, value));
    }

    private void clampButton(Button button) {
        float radius = (button.r + 8) * controlSize;
        button.x = inside(button.x, radius, width);
        button.y = inside(button.y, radius, height);
    }

    private void clampPositions() {
        jx = inside(jx, 94 * controlSize, width);
        jy = inside(jy, 94 * controlSize, height);
        for (Button button : buttons) clampButton(button);
        if (settings != null) clampButton(settings);
    }

    private static KeyChoice choiceForScan(int scan) {
        for (KeyChoice choice : KEY_CHOICES) if (choice.scan == scan) return choice;
        return null;
    }

    private void addDefault(String id, int scan, float x, float y, float radius, boolean legacy) {
        KeyChoice choice = choiceForScan(scan);
        if (legacy) {
            x = prefs.getFloat("x" + scan, x / width) * width;
            y = prefs.getFloat("y" + scan, y / height) * height;
        }
        buttons.add(new Button(id, scan, choice.label, radius, choice.color, x, y));
    }

    private void createDefaults(boolean legacy) {
        buttons.clear();
        addDefault("default-light", 13, width - 62, height - 110, 45, legacy);
        addDefault("default-defend", 14, width - 62, height - 220, 43, legacy);
        addDefault("default-heavy", 8, width - 62, height - 330, 43, legacy);
        addDefault("default-menu", 43, width - 246, 54, 31, legacy);
        addDefault("default-left-soft", 16, width - 62, 54, 31, legacy);
        addDefault("default-right-soft", 41, 64, 54, 31, legacy);
        float sx = width - 154;
        float sy = 54;
        jx = 120;
        jy = height - 120;
        if (legacy) {
            sx = prefs.getFloat("x0", sx / width) * width;
            sy = prefs.getFloat("y0", sy / height) * height;
            jx = prefs.getFloat("jx", jx / width) * width;
            jy = prefs.getFloat("jy", jy / height) * height;
        }
        settings = new Button("settings", 0, "设置", 31, 0xff7966b0, sx, sy);
        joystickVisible = true;
    }

    private float fraction(JSONObject object, String name, float fallback) {
        return bounded((float) object.optDouble(name, fallback), 0, 1, fallback);
    }

    private void loadLayout() {
        String saved = prefs.getString(LAYOUT_KEY, null);
        createDefaults(true);
        if (saved != null) {
            try {
                JSONObject layout = new JSONObject(saved);
                if (layout.getInt("version") != LAYOUT_VERSION) throw new JSONException("布局版本不支持");
                JSONArray records = layout.getJSONArray("buttons");
                ArrayList<Button> restored = new ArrayList<>();
                Set<String> ids = new HashSet<>();
                ids.add("settings");
                for (int index = 0; index < records.length(); index++) {
                    JSONObject record = records.getJSONObject(index);
                    int scan = record.getInt("scan");
                    KeyChoice choice = choiceForScan(scan);
                    if (choice == null) continue;
                    int secondaryScan = record.optInt("secondaryScan", -1);
                    KeyChoice secondaryChoice = choiceForScan(secondaryScan);
                    if (secondaryChoice == null) secondaryScan = -1;
                    String id = record.optString("id", "");
                    if (id.isEmpty() || ids.contains(id)) id = UUID.randomUUID().toString();
                    ids.add(id);
                    float radius = bounded((float) record.optDouble("radius", 31),
                            MIN_BUTTON_RADIUS, MAX_BUTTON_RADIUS, 31);
                    String fallbackLabel = secondaryScan >= 0
                            ? comboLabel(choice, secondaryChoice) : choice.label;
                    restored.add(new Button(id, scan, secondaryScan,
                            record.optString("label", fallbackLabel), radius, record.optInt("color", choice.color),
                            fraction(record, "x", .5f) * width, fraction(record, "y", .5f) * height));
                }
                buttons.clear();
                buttons.addAll(restored);
                joystickVisible = layout.optBoolean("joystickVisible", true);
                jx = fraction(layout, "jx", jx / width) * width;
                jy = fraction(layout, "jy", jy / height) * height;
                JSONObject savedSettings = layout.optJSONObject("settings");
                if (savedSettings != null) {
                    settings.x = fraction(savedSettings, "x", settings.x / width) * width;
                    settings.y = fraction(savedSettings, "y", settings.y / height) * height;
                }
            } catch (JSONException exception) {
                // 异常记录另存，仍可使用旧版归一化位置管理按键。
                prefs.edit().putString("layout_v2_unreadable", saved).apply();
                Toast.makeText(activity, "已保留异常布局记录，暂加载旧布局", Toast.LENGTH_LONG).show();
            }
        }
        layoutLoaded = true;
        clampPositions();
        saveLayout();
    }

    void saveLayout() {
        if (!layoutLoaded || settings == null || width <= 0 || height <= 0) return;
        try {
            JSONArray records = new JSONArray();
            for (Button button : buttons) {
                JSONObject record = new JSONObject();
                record.put("id", button.id);
                record.put("scan", button.scan);
                if (button.secondaryScan >= 0) record.put("secondaryScan", button.secondaryScan);
                record.put("label", button.label);
                record.put("radius", button.r);
                record.put("color", button.color);
                record.put("x", button.x / width);
                record.put("y", button.y / height);
                records.put(record);
            }
            JSONObject savedSettings = new JSONObject();
            savedSettings.put("x", settings.x / width);
            savedSettings.put("y", settings.y / height);
            JSONObject layout = new JSONObject();
            layout.put("version", LAYOUT_VERSION);
            layout.put("buttons", records);
            layout.put("settings", savedSettings);
            layout.put("joystickVisible", joystickVisible);
            layout.put("jx", jx / width);
            layout.put("jy", jy / height);
            // 旧键位坐标只在首次迁移时读取，新列表按唯一 id 保存同码按钮。
            prefs.edit().putString(LAYOUT_KEY, layout.toString())
                    .putFloat("jx", jx / width).putFloat("jy", jy / height).apply();
        } catch (JSONException exception) {
            Toast.makeText(activity, "按键布局保存失败", Toast.LENGTH_LONG).show();
        }
    }

    String[] keyChoiceNames() {
        String[] names = new String[KEY_CHOICES.length];
        for (int index = 0; index < names.length; index++) names[index] = KEY_CHOICES[index].description;
        return names;
    }

    int[] keyChoiceScans() {
        int[] scans = new int[KEY_CHOICES.length];
        for (int index = 0; index < scans.length; index++) scans[index] = KEY_CHOICES[index].scan;
        return scans;
    }

    String[] buttonSizeNames() {
        String[] names = new String[buttons.size()];
        for (int index = 0; index < buttons.size(); index++) {
            Button button = buttons.get(index);
            names[index] = (index + 1) + ". " + describeButton(button) + "（半径 " + Math.round(button.r)
                    + "，位置 " + Math.round(button.x / width * 100) + "%/"
                    + Math.round(button.y / height * 100) + "%）";
        }
        return names;
    }

    String[] buttonIds() {
        String[] ids = new String[buttons.size()];
        for (int index = 0; index < buttons.size(); index++) ids[index] = buttons.get(index).id;
        return ids;
    }

    float buttonRadius(String id) {
        Button button = findButton(id);
        return button == null ? 31 : button.r;
    }

    void setButtonRadius(String id, float radius) {
        Button button = findButton(id);
        if (button == null) return;
        button.r = bounded(radius, MIN_BUTTON_RADIUS, MAX_BUTTON_RADIUS, 31);
        clampButton(button);
        saveLayout();
        invalidate();
    }

    private Button findButton(String id) {
        for (Button button : buttons) if (button.id.equals(id)) return button;
        return null;
    }

    private static String describeButton(Button button) {
        if (button.secondaryScan < 0) return button.label;
        KeyChoice first = choiceForScan(button.scan);
        KeyChoice second = choiceForScan(button.secondaryScan);
        if (first == null || second == null) return button.label;
        return button.label + "（" + first.description + " + " + second.description + "）";
    }

    private static String comboLabel(KeyChoice first, KeyChoice second) {
        return shortKeyName(first.scan) + "+" + shortKeyName(second.scan);
    }

    private static String shortKeyName(int scan) {
        switch (scan) {
            case 39: return "0";
            case 30: return "1";
            case 31: return "2";
            case 32: return "3";
            case 33: return "4";
            case 34: return "5";
            case 35: return "6";
            case 36: return "7";
            case 37: return "8";
            case 38: return "9";
            case 85: return "*";
            case 50: return "#";
            case 26: return "W";
            case 22: return "S";
            case 4: return "A";
            case 7: return "D";
            case 16: return "M";
            case 41: return "Esc";
            case 61: return "F4";
            case 13: return "J";
            case 14: return "K";
            case 8: return "E";
            case 43: return "Tab";
            default: return Integer.toString(scan);
        }
    }

    private boolean vacant(float x, float y, float radius) {
        if (Math.hypot(x - settings.x, y - settings.y) < radius + (settings.r + 8) * controlSize) return false;
        if (joystickVisible && Math.hypot(x - jx, y - jy) < radius + 110 * controlSize) return false;
        for (Button button : buttons) {
            if (Math.hypot(x - button.x, y - button.y) < radius + (button.r + 8) * controlSize) return false;
        }
        return true;
    }

    private boolean positionNewButton(Button button) {
        float radius = (button.r + 8) * controlSize;
        float step = radius * 2 + 10;
        float firstY = 110 + radius;
        for (float y = firstY; y <= height - radius; y += step) {
            for (float x = radius; x <= width - radius; x += step) {
                if (vacant(x, y, radius)) {
                    button.x = x;
                    button.y = y;
                    return true;
                }
            }
        }
        return false;
    }

    void addKey(int choiceIndex) {
        if (choiceIndex < 0 || choiceIndex >= KEY_CHOICES.length) return;
        KeyChoice choice = KEY_CHOICES[choiceIndex];
        Button button = new Button(UUID.randomUUID().toString(), choice.scan, choice.label, 31, choice.color, 0, 0);
        if (!positionNewButton(button)) {
            Toast.makeText(activity, "没有足够的空位，请先移动或删除部分按键", Toast.LENGTH_LONG).show();
            return;
        }
        editPositions();
        buttons.add(button);
        saveLayout();
        invalidate();
    }

    void addComboKey(int firstIndex, int secondIndex) {
        if (firstIndex < 0 || firstIndex >= KEY_CHOICES.length
                || secondIndex < 0 || secondIndex >= KEY_CHOICES.length) return;
        KeyChoice first = KEY_CHOICES[firstIndex];
        KeyChoice second = KEY_CHOICES[secondIndex];
        Button button = new Button(UUID.randomUUID().toString(), first.scan, second.scan,
                comboLabel(first, second), 31, first.color, 0, 0);
        if (!positionNewButton(button)) {
            Toast.makeText(activity, "没有足够的空位，请先移动或删除部分按键", Toast.LENGTH_LONG).show();
            return;
        }
        editPositions();
        buttons.add(button);
        saveLayout();
        invalidate();
    }

    void addT9Grid() {
        int[] scans = {30, 31, 32, 33, 34, 35, 36, 37, 38, 85, 39, 50};
        Set<Integer> existing = new HashSet<>();
        for (Button button : buttons) {
            if (button.secondaryScan < 0) existing.add(button.scan);
        }
        ArrayList<Button> additions = new ArrayList<>();
        float hitRadius = Math.min((31 + 8) * controlSize, (height - 89) / 8);
        float buttonRadius = Math.max(MIN_BUTTON_RADIUS, hitRadius / controlSize - 8);
        float spacing = 2 * (buttonRadius + 8) * controlSize + 8;
        float startX = (width - 2 * spacing) / 2;
        float totalGridHeight = 8 * (buttonRadius + 8) * controlSize + 24;
        float startY = 65 + (height - 65 - totalGridHeight) / 2 + (buttonRadius + 8) * controlSize;
        for (int index = 0; index < scans.length; index++) {
            int scan = scans[index];
            if (existing.contains(scan)) continue;
            KeyChoice choice = choiceForScan(scan);
            float targetX = startX + index % 3 * spacing;
            float targetY = startY + index / 3 * spacing;
            Button button = new Button(UUID.randomUUID().toString(), choice.scan, choice.label,
                    buttonRadius, choice.color, targetX, targetY);
            float targetRadius = (button.r + 8) * controlSize;
            if (vacant(targetX, targetY, targetRadius)) {
                button.x = targetX;
                button.y = targetY;
            } else if (!positionNewButton(button)) {
                for (Button addition : additions) buttons.remove(addition);
                Toast.makeText(activity, "没有足够的空位添加完整 T9，请先移动或删除部分按键", Toast.LENGTH_LONG).show();
                return;
            }
            buttons.add(button);
            additions.add(button);
        }
        if (additions.isEmpty()) {
            Toast.makeText(activity, "T9 数字和符号键已齐全", Toast.LENGTH_SHORT).show();
            return;
        }
        editPositions();
        saveLayout();
        invalidate();
    }

    String[] removableNames() {
        String[] names = new String[buttons.size() + (joystickVisible ? 1 : 0)];
        for (int index = 0; index < buttons.size(); index++) {
            Button button = buttons.get(index);
            names[index] = describeButton(button) + "（" + Math.round(button.x / width * 100) + "%，"
                    + Math.round(button.y / height * 100) + "%）";
        }
        if (joystickVisible) names[buttons.size()] = "摇杆";
        return names;
    }

    void removeControls(boolean[] selected) {
        releaseAll();
        int count = buttons.size();
        if (joystickVisible && selected.length > count && selected[count]) joystickVisible = false;
        for (int index = count - 1; index >= 0; index--) {
            if (index < selected.length && selected[index]) buttons.remove(index);
        }
        saveLayout();
        invalidate();
    }

    @Override
    protected void onSizeChanged(int w, int h, int oldw, int oldh) {
        if (w <= 0 || h <= 0) return;
        releaseAll();
        float previousWidth = width;
        float previousHeight = height;
        scale = Math.min(w / 960f, h / 540f);
        width = w / scale;
        height = h / scale;
        float left = width / 2 - 225;
        addArea.set(left, 8, left + 144, 65);
        deleteArea.set(left + 153, 8, left + 297, 65);
        doneArea.set(left + 306, 8, left + 450, 65);
        if (!layoutLoaded) loadLayout();
        else {
            for (Button button : buttons) {
                button.x = button.x / previousWidth * width;
                button.y = button.y / previousHeight * height;
            }
            settings.x = settings.x / previousWidth * width;
            settings.y = settings.y / previousHeight * height;
            jx = jx / previousWidth * width;
            jy = jy / previousHeight * height;
            clampPositions();
            saveLayout();
        }
    }

    private boolean hits(Button button, float x, float y) {
        return Math.hypot(x - button.x, y - button.y) < (button.r + 8) * controlSize;
    }

    // 与绘制层级一致，设置置顶，其次逆序查游戏按钮，最后才命中摇杆。
    private Button topButton(float x, float y) {
        if (settings != null && hits(settings, x, y)) return settings;
        for (int index = buttons.size() - 1; index >= 0; index--) {
            Button button = buttons.get(index);
            if (hits(button, x, y)) return button;
        }
        return null;
    }

    private void clearDrag() {
        dragPointer = -1;
        dragButton = null;
        dragJoystick = false;
    }

    private boolean editTouch(MotionEvent event) {
        int action = event.getActionMasked();
        if (action == MotionEvent.ACTION_DOWN) {
            float x = event.getX() / scale;
            float y = event.getY() / scale;
            if (addArea.contains(x, y)) {
                releaseAll();
                pendingDialog = new Runnable() {
                    public void run() { activity.showAddKeyDialog(); }
                };
                return true;
            }
            if (deleteArea.contains(x, y)) {
                releaseAll();
                deleting = !deleting;
                invalidate();
                return true;
            }
            if (doneArea.contains(x, y)) {
                finishEditing();
                return true;
            }
            Button button = topButton(x, y);
            if (deleting) {
                releaseAll();
                if (button == settings) Toast.makeText(activity, "设置入口始终保留", Toast.LENGTH_SHORT).show();
                else if (button != null) buttons.remove(button);
                else if (joystickVisible && Math.hypot(x - jx, y - jy) < 110 * controlSize) joystickVisible = false;
                saveLayout();
                invalidate();
                return true;
            }
            dragPointer = event.getPointerId(0);
            dragButton = button;
            if (button != null) {
                offsetX = x - button.x;
                offsetY = y - button.y;
            } else if (joystickVisible && Math.hypot(x - jx, y - jy) < 110 * controlSize) {
                dragJoystick = true;
                offsetX = x - jx;
                offsetY = y - jy;
            }
        } else if (action == MotionEvent.ACTION_MOVE) {
            int index = event.findPointerIndex(dragPointer);
            if (index < 0) return true;
            float x = event.getX(index) / scale;
            float y = event.getY(index) / scale;
            if (dragButton != null) {
                dragButton.x = x - offsetX;
                dragButton.y = y - offsetY;
                clampButton(dragButton);
            } else if (dragJoystick) {
                jx = inside(x - offsetX, 94 * controlSize, width);
                jy = inside(y - offsetY, 94 * controlSize, height);
            }
        } else if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL
                || (action == MotionEvent.ACTION_POINTER_UP
                && event.getPointerId(event.getActionIndex()) == dragPointer)) {
            clearDrag();
            saveLayout();
        }
        invalidate();
        return true;
    }

    @Override
    public boolean onTouchEvent(MotionEvent event) {
        int action = event.getActionMasked();
        if (pendingDialog != null && action == MotionEvent.ACTION_DOWN) releaseAll();
        if (pendingDialog != null) {
            if (action == MotionEvent.ACTION_CANCEL) releaseAll();
            else if (action == MotionEvent.ACTION_UP) {
                final Runnable dialog = pendingDialog;
                // 手势结束并返回输入分发后再切换窗口，避免双指 MOVE 仍投向旧窗口。
                post(new Runnable() {
                    public void run() {
                        if (pendingDialog != dialog) return;
                        pendingDialog = null;
                        if (isShown() && hasWindowFocus()) dialog.run();
                    }
                });
            }
            return true;
        }
        if (editing) return editTouch(event);
        int actionIndex = event.getActionIndex();
        int pointerId = event.getPointerId(actionIndex);
        if (action == MotionEvent.ACTION_CANCEL) {
            releaseAll();
            return true;
        }
        if (action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_POINTER_DOWN) {
            float x = event.getX(actionIndex) / scale;
            float y = event.getY(actionIndex) / scale;
            Button button = topButton(x, y);
            if (button == settings) {
                releaseAll();
                pendingDialog = new Runnable() {
                    public void run() { activity.showDisplaySettings(); }
                };
                return true;
            }
            if (button != null) {
                owners.put(pointerId, button);
                performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY);
            } else if (joystickVisible && joystick < 0 && Math.hypot(x - jx, y - jy) < 110 * controlSize) {
                joystick = pointerId;
            }
        }
        if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_POINTER_UP) {
            owners.remove(pointerId);
            if (pointerId == joystick) {
                joystick = -1;
                dx = dy = 0;
            }
        }
        Set<Integer> next = new HashSet<>();
        ArrayList<Button> ownedButtons = new ArrayList<>();
        activeButtons.clear();
        for (int index = 0; index < event.getPointerCount(); index++) {
            if ((action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_POINTER_UP) && index == actionIndex) continue;
            int id = event.getPointerId(index);
            float x = event.getX(index) / scale;
            float y = event.getY(index) / scale;
            if (id == joystick) {
                float vx = x - jx;
                float vy = y - jy;
                double length = Math.hypot(vx, vy);
                float factor = length > 62 * controlSize ? (float) (62 * controlSize / length) : 1;
                dx = vx * factor / controlSize;
                dy = vy * factor / controlSize;
                if (length > 17 * controlSize) {
                    if (Math.abs(vx) > length * .38) next.add(vx < 0 ? 4 : 7);
                    if (Math.abs(vy) > length * .38) next.add(vy < 0 ? 26 : 22);
                }
            }
            Button button = owners.get(id);
            if (button != null && hits(button, x, y)) {
                ownedButtons.add(button);
                activeButtons.add(button.id);
            }
        }
        next.addAll(collectButtonScans(ownedButtons));
        // 一次提交所有扫描码边沿，原生帧快照不会读到组合键的中间状态。
        KeyChanges changes = changesBetween(held, next);
        applyKeyChanges(changes);
        held.clear();
        held.addAll(next);
        invalidate();
        return true;
    }

    private static int[] scansArray(Set<Integer> scans) {
        int[] values = new int[scans.size()];
        int index = 0;
        for (int scan : scans) values[index++] = scan;
        return values;
    }

    private void applyKeyChanges(KeyChanges changes) {
        if (changes.pressed.isEmpty() && changes.released.isEmpty()) return;
        GameActivity.touchKeys(scansArray(changes.pressed), scansArray(changes.released));
        for (int scan : changes.released) notifyPlatformKey(scan, false);
        for (int scan : changes.pressed) notifyPlatformKey(scan, true);
    }

    private void notifyPlatformKey(int scan, boolean down) {
        // E32 只通过批次快照读取输入。Legacy 后端仍依赖右软键的 SDL 事件。
        if (scan == 41 && !GameActivity.usesSoftwareCore()) {
            if (down) SDLActivity.onNativeKeyDown(KeyEvent.KEYCODE_ESCAPE);
            else SDLActivity.onNativeKeyUp(KeyEvent.KEYCODE_ESCAPE);
        }
    }

    void releaseAll() {
        pendingDialog = null;
        if (held.contains(41)) notifyPlatformKey(41, false);
        held.clear();
        owners.clear();
        activeButtons.clear();
        joystick = -1;
        dx = dy = 0;
        clearDrag();
        GameActivity.clearTouch();
        invalidate();
    }

    @Override
    public void onWindowFocusChanged(boolean hasWindowFocus) {
        if (!hasWindowFocus) {
            releaseAll();
            saveLayout();
        }
        super.onWindowFocusChanged(hasWindowFocus);
    }

    @Override
    protected void onDetachedFromWindow() {
        releaseAll();
        saveLayout();
        super.onDetachedFromWindow();
    }

    private void metalButton(Canvas c,Button b,boolean active){c.save();c.translate(b.x,b.y);c.scale(controlSize,controlSize);c.translate(-b.x,-b.y);float press=active?3:0,r=b.r;paint.clearShadowLayer();paint.setStyle(Paint.Style.FILL);paint.setColor(0x99000000);c.drawCircle(b.x+2,b.y+6,r+5,paint);paint.setShader(new LinearGradient(b.x-r,b.y-r,b.x+r,b.y+r,active?0xfff2f6f7:0xffdce5e9,active?0xff697982:0xff596975,Shader.TileMode.CLAMP));c.drawCircle(b.x,b.y+press,r+5,paint);paint.setShader(null);paint.setShader(new LinearGradient(b.x-r,b.y-r,b.x+r,b.y+r,active?0xffd9fff5:b.color,active?0xff247d75:0xff263947,Shader.TileMode.CLAMP));c.drawCircle(b.x,b.y+press,r,paint);paint.setShader(null);paint.setStyle(Paint.Style.STROKE);paint.setStrokeWidth(1.5f);paint.setColor(active?0xfff5ffff:0x99e9f5fa);c.drawCircle(b.x,b.y+press,r-3,paint);paint.setStyle(Paint.Style.FILL);paint.setTypeface(Typeface.create("sans-serif-condensed",Typeface.BOLD));paint.setTextAlign(Paint.Align.CENTER);paint.setTextSize(b.label.length()>1?11:24);paint.setColor(active?0xff183235:0xfff3f8fa);c.drawText(b.label,b.x,b.y+press+(b.label.length()>1?4:8),paint);c.restore();}
    private void joystick(Canvas c){c.save();c.translate(jx,jy);c.scale(controlSize,controlSize);c.translate(-jx,-jy);float r=89;paint.clearShadowLayer();paint.setStyle(Paint.Style.FILL);paint.setColor(0x88000000);c.drawCircle(jx,jy+5,r+5,paint);paint.setShader(new LinearGradient(jx-r,jy-r,jx+r,jy+r,0xb9455660,0x99404c55,Shader.TileMode.CLAMP));c.drawCircle(jx,jy,r,paint);paint.setShader(null);paint.setStyle(Paint.Style.STROKE);paint.setStrokeWidth(2);paint.setColor(0x99e1edf2);c.drawCircle(jx,jy,r,paint);paint.setStrokeWidth(1);paint.setColor(0x557f99a5);c.drawCircle(jx,jy,60,paint);paint.setStyle(Paint.Style.FILL);float kx=jx+dx,ky=jy+dy;paint.setColor(0x66000000);c.drawCircle(kx+1,ky+4,38,paint);paint.setShader(new LinearGradient(kx-30,ky-33,kx+32,ky+38,joystick>=0?0xffe8f1f2:0xffaab8bf,joystick>=0?0xff687985:0xff56656e,Shader.TileMode.CLAMP));c.drawCircle(kx,ky,36,paint);paint.setShader(null);paint.setStyle(Paint.Style.STROKE);paint.setStrokeWidth(2);paint.setColor(0xffe0e8ec);c.drawCircle(kx,ky,35,paint);paint.setStyle(Paint.Style.FILL);c.restore();}

    private void editorButton(Canvas canvas, RectF area, String label, boolean selected) {
        paint.setStyle(Paint.Style.FILL);
        paint.setColor(selected ? 0xeea33e35 : 0xee15232f);
        canvas.drawRoundRect(area, 12, 12, paint);
        paint.setColor(Color.WHITE);
        paint.setTypeface(Typeface.create("sans-serif", Typeface.BOLD));
        paint.setTextAlign(Paint.Align.CENTER);
        paint.setTextSize(16);
        canvas.drawText(label, area.centerX(), area.centerY() + 6, paint);
    }

    @Override
    protected void onDraw(Canvas canvas) {
        canvas.save();
        canvas.scale(scale, scale);
        int layer = canvas.saveLayerAlpha(0, 0, width, height, editing ? 255 : (int) (opacity * 255));
        if (joystickVisible) joystick(canvas);
        for (Button button : buttons) metalButton(canvas, button, activeButtons.contains(button.id) || button == dragButton);
        if (settings != null) metalButton(canvas, settings, settings == dragButton);
        canvas.restoreToCount(layer);
        if (editing) {
            editorButton(canvas, addArea, "添加", false);
            editorButton(canvas, deleteArea, deleting ? "删除中" : "删除", deleting);
            editorButton(canvas, doneArea, "完成", false);
            paint.setColor(0xee15232f);
            canvas.drawRoundRect(width / 2 - 225, 70, width / 2 + 225, 103, 8, 8, paint);
            paint.setColor(Color.WHITE);
            paint.setTextSize(13);
            canvas.drawText(deleting ? "点击要删除的按键或摇杆" : "拖动按键或摇杆调整位置", width / 2, 92, paint);
        }
        canvas.restore();
    }
}
