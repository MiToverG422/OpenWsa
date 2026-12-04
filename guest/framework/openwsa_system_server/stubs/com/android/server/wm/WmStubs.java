package com.android.server.wm;
import android.app.ActivityOptions;
import android.app.IActivityTaskManager;
import android.content.pm.ActivityInfo;
import android.graphics.Rect;
import com.android.server.policy.WindowManagerPolicy;
import java.util.List;

class Task {}
class ActivityRecord {}
class ActivityStarter { public static class Request {} }
class LaunchParamsController {
    public static class LaunchParams {
        public TaskDisplayArea mPreferredTaskDisplayArea;
        public int mWindowingMode;
        public final Rect mBounds = new Rect();
        public void set(LaunchParams other) {}
    }
    public interface LaunchParamsModifier {
        void flushLog();
        int onCalculate(Task task, ActivityInfo.WindowLayout layout, ActivityRecord activity,
                ActivityRecord source, ActivityOptions options, ActivityStarter.Request request,
                int phase, LaunchParams currentParams, LaunchParams outParams);
    }
    public void registerModifier(LaunchParamsModifier modifier) {}
}
class ActivityTaskSupervisor {
    public LaunchParamsController getLaunchParamsController() { return null; }
}
abstract class ActivityTaskManagerService implements IActivityTaskManager {
    public ActivityTaskSupervisor mTaskSupervisor;
}
