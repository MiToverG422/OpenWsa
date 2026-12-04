package com.microsoft.windows.service;

import android.app.ActivityManager;
import android.app.ActivityTaskManager;
import android.app.KeyguardManager;
import android.app.TaskInfo;
import android.app.TaskStackListener;
import android.content.ComponentName;
import android.content.Context;
import android.content.pm.PackageManager;
import android.content.res.Configuration;
import android.graphics.Rect;
import android.hardware.display.DisplayManager;
import android.os.Handler;
import android.os.Looper;
import android.view.Display;

import com.android.server.adb.WsaBridge;
import org.json.JSONArray;
import org.json.JSONObject;

import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.List;
import java.util.concurrent.atomic.AtomicBoolean;

/** Observe app tasks without replacing the platform Shell's task organizer. */
final class NativeTaskMonitor extends TaskStackListener implements WsaBridge.NativeTasks {
    private final ActivityManager activity;
    private final DisplayManager displays;
    private final KeyguardManager keyguard;
    private final PackageManager packages;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private final AtomicBoolean notificationPending = new AtomicBoolean();

    // The platform-only members are absent from the SDK used to build this service.
    private final Field userId = TaskInfo.class.getField("userId");
    private final Method activityType = TaskInfo.class.getMethod("getActivityType");
    private final Method displayId = TaskInfo.class.getMethod("getDisplayId");
    private final Method configuration = TaskInfo.class.getMethod("getConfiguration");
    private final Field window = Configuration.class.getField("windowConfiguration");
    private final Method bounds = window.getType().getMethod("getBounds");
    private final Method uniqueId = Display.class.getMethod("getUniqueId");

    NativeTaskMonitor(Context context) throws ReflectiveOperationException {
        activity = context.getSystemService(ActivityManager.class);
        displays = context.getSystemService(DisplayManager.class);
        keyguard = context.getSystemService(KeyguardManager.class);
        packages = context.getPackageManager();
    }

    void start() {
        keyguard.addDeviceLockedStateListener(handler::post, locked -> onTaskStackChanged());
        keyguard.addKeyguardLockedStateListener(handler::post, showing -> onTaskStackChanged());
        ActivityTaskManager.getInstance().registerTaskStackListener(this);
        WsaBridge.setNativeTasks(this);
        onTaskStackChanged();
    }

    @Override public void onTaskCreated(int id, ComponentName activity) { onTaskStackChanged(); }
    @Override public void onTaskRemoved(int id) { onTaskStackChanged(); }
    @Override public void onTaskMovedToFront(ActivityManager.RunningTaskInfo task) { onTaskStackChanged(); }
    @Override public void onTaskDisplayChanged(int id, int display) { onTaskStackChanged(); }

    @Override
    public void onTaskStackChanged() {
        if (notificationPending.compareAndSet(false, true)) {
            handler.postDelayed(() -> {
                notificationPending.set(false);
                WsaBridge.notifyNativeTasksChanged();
            }, 48);
        }
    }

    private List<ActivityManager.RunningTaskInfo> running() {
        return activity.getRunningTasks(256);
    }

    private boolean desktopTask(ActivityManager.RunningTaskInfo task) throws ReflectiveOperationException {
        return task.taskId > 2 && task.baseActivity != null && task.topActivity != null
                && userId.getInt(task) == 0 && (int) activityType.invoke(task) == 1
                && !task.baseActivity.getPackageName().equals("com.android.systemui");
    }

    @Override
    public String snapshot() throws Exception {
        JSONArray result = new JSONArray();
        if (keyguard.isDeviceLocked()) return result.toString();
        for (ActivityManager.RunningTaskInfo task : running()) {
            if (!desktopTask(task)) continue;
            int logicalId = (int) displayId.invoke(task);
            Display display = displays.getDisplay(logicalId);
            if (display == null) continue;
            String unique = (String) uniqueId.invoke(display);
            if (unique == null || !unique.startsWith("local:")) continue;
            long physical = Long.parseUnsignedLong(unique.substring("local:".length()));
            Rect rect = (Rect) bounds.invoke(window.get(configuration.invoke(task)));
            if (rect.isEmpty()) continue;
            String pkg = task.baseActivity.getPackageName();
            String title = pkg;
            try {
                title = packages.getApplicationLabel(packages.getApplicationInfo(pkg, 0)).toString();
            } catch (PackageManager.NameNotFoundException ignored) {}
            result.put(new JSONObject().put("taskId", task.taskId).put("packageName", pkg)
                    .put("title", title).put("displayId", logicalId)
                    .put("physicalDisplayId", Long.toUnsignedString(physical))
                    .put("left", rect.left).put("top", rect.top).put("right", rect.right)
                    .put("bottom", rect.bottom).put("visible", task.isVisible()));
        }
        return result.toString();
    }

    @Override
    public int displayForVisibleTask(int id) throws Exception {
        if (keyguard.isDeviceLocked()) return -1;
        for (ActivityManager.RunningTaskInfo task : running()) {
            if (task.taskId == id && task.isVisible() && desktopTask(task)) {
                return (int) displayId.invoke(task);
            }
        }
        return -1;
    }

    @Override
    public boolean control(int id, boolean close) throws Exception {
        if (id <= 2 || keyguard.isDeviceLocked()) return false;
        for (ActivityManager.RunningTaskInfo task : running()) {
            if (task.taskId == id && desktopTask(task)) {
                if (close) return ActivityTaskManager.getService().removeTask(id);
                ActivityTaskManager.getService().setFocusedTask(id);
                return true;
            }
        }
        return false;
    }
}
