package com.android.wm.shell;

import android.app.ActivityManager;
import android.util.Slog;
import android.view.SurfaceControl;
import android.window.TaskAppearedInfo;
import android.window.TaskOrganizer;

import java.io.PrintWriter;
import java.util.List;
import java.util.concurrent.Executor;

/**
 * Clean, lightweight Android 17 ShellTaskOrganizer for OpenWSA.
 * Directly bridges android.window.TaskOrganizer -> com.microsoft.windows.shell.WsaTaskManager
 * without dragging in 1,770 classes of mobile AOSP wm.shell bloat.
 */
public class ShellTaskOrganizer extends TaskOrganizer {
    private static final String TAG = "OpenWsaTaskOrganizer";

    public interface TaskListener {
        default void onTaskAppeared(ActivityManager.RunningTaskInfo taskInfo, SurfaceControl leash) {}
        default void onTaskInfoChanged(ActivityManager.RunningTaskInfo taskInfo) {}
        default void onTaskVanished(ActivityManager.RunningTaskInfo taskInfo) {}
        default void onBackPressedOnTaskRoot(ActivityManager.RunningTaskInfo taskInfo) {}
        default boolean supportCompatUI() { return true; }
        default void attachChildSurfaceToTask(int taskId, SurfaceControl.Builder b) {
            throw new IllegalStateException("This task listener doesn't support child surface attachment.");
        }
        default void reparentChildSurfaceToTask(int taskId, SurfaceControl sc, SurfaceControl.Transaction t) {
            throw new IllegalStateException("This task listener doesn't support child surface reparent.");
        }
        default void dump(PrintWriter pw, String prefix) {}
    }

    private volatile TaskListener mListener;
    private volatile boolean mRegistered;

    public ShellTaskOrganizer(Executor executor) {
        super(null, executor);
    }

    public ShellTaskOrganizer() {
        super();
    }

    public void addListenerForType(TaskListener listener, int... listenerTypes) {
        mListener = listener;
        Slog.i(TAG, "Registered TaskListener: " + listener);
    }

    public synchronized void registerAndStart(TaskListener listener) {
        mListener = listener;
        if (mRegistered) {
            return;
        }
        mRegistered = true;
        try {
            List<TaskAppearedInfo> infos = registerOrganizer();
            int count = (infos != null) ? infos.size() : 0;
            Slog.i(TAG, "registerOrganizer() succeeded, existing tasks=" + count);
            if (infos != null && listener != null) {
                for (TaskAppearedInfo info : infos) {
                    if (info != null && info.getTaskInfo() != null) {
                        try {
                            listener.onTaskAppeared(info.getTaskInfo(), info.getLeash());
                        } catch (Throwable t) {
                            Slog.w(TAG, "Error dispatching initial task " + info.getTaskInfo().taskId, t);
                        }
                    }
                }
            }
        } catch (Throwable t) {
            mRegistered = false;
            Slog.e(TAG, "registerOrganizer() failed", t);
        }
    }

    @Override
    public void onTaskAppeared(ActivityManager.RunningTaskInfo taskInfo, SurfaceControl leash) {
        TaskListener l = mListener;
        if (l != null && taskInfo != null) {
            try {
                l.onTaskAppeared(taskInfo, leash);
            } catch (Throwable t) {
                Slog.w(TAG, "onTaskAppeared error taskId=" + taskInfo.taskId, t);
            }
        }
    }

    @Override
    public void onTaskInfoChanged(ActivityManager.RunningTaskInfo taskInfo) {
        TaskListener l = mListener;
        if (l != null && taskInfo != null) {
            try {
                l.onTaskInfoChanged(taskInfo);
            } catch (Throwable t) {
                Slog.w(TAG, "onTaskInfoChanged error taskId=" + taskInfo.taskId, t);
            }
        }
    }

    @Override
    public void onTaskVanished(ActivityManager.RunningTaskInfo taskInfo) {
        TaskListener l = mListener;
        if (l != null && taskInfo != null) {
            try {
                l.onTaskVanished(taskInfo);
            } catch (Throwable t) {
                Slog.w(TAG, "onTaskVanished error taskId=" + taskInfo.taskId, t);
            }
        }
    }

    @Override
    public void onBackOnTaskRoot(ActivityManager.RunningTaskInfo taskInfo, boolean isFromBackPress,
                                 boolean isOptInOnBackInvoked, boolean hasOpaqueSibling) {
        if (!isFromBackPress) return;
        TaskListener l = mListener;
        if (l != null && taskInfo != null) {
            try {
                l.onBackPressedOnTaskRoot(taskInfo);
            } catch (Throwable t) {
                Slog.w(TAG, "onBackPressedOnTaskRoot error taskId=" + taskInfo.taskId, t);
            }
        }
    }
}
