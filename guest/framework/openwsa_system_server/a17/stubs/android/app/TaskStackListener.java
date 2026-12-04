package android.app;

import android.content.ComponentName;

/** Compile-only signatures from the A17 framework. */
public class TaskStackListener {
    public void onTaskStackChanged() {}
    public void onTaskCreated(int taskId, ComponentName activity) {}
    public void onTaskRemoved(int taskId) {}
    public void onTaskMovedToFront(ActivityManager.RunningTaskInfo task) {}
    public void onTaskDisplayChanged(int taskId, int displayId) {}
}
