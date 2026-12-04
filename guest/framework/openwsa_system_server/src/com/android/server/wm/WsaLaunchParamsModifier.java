package com.android.server.wm;

import android.app.ActivityOptions;
import android.app.ActivityTaskManager;
import android.content.Context;
import android.content.pm.ActivityInfo;
import android.graphics.Rect;
import android.os.IBinder;
import android.os.ServiceManager;
import android.util.Slog;
import com.microsoft.windows.service.Bounds;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;

/**
 * OpenWSA clean-room open-source desktop LaunchParamsModifier.
 * Applies host-synchronized display stable & maximized bounds for Android tasks on Windows.
 */
public final class WsaLaunchParamsModifier implements LaunchParamsController.LaunchParamsModifier {
    private static final String TAG = "OpenWsaLaunchParams";
    private static final int WINDOWING_MODE_FULLSCREEN = 1;
    private static final int WINDOWING_MODE_FREEFORM = 5;
    private static final int RESULT_SKIP = 0;
    private static final int RESULT_CONTINUE = 2;

    // Android 15 AppCompat orientation & aspect-ratio overrides (allows portrait-locked & camera apps
    // to fill desktop landscape windows edge-to-edge even when calling setRequestedOrientation() at runtime)
    private static final long CHANGE_OVERRIDE_ANY_ORIENTATION = 265464455L;
    private static final long CHANGE_OVERRIDE_UNDEFINED_ORIENTATION_TO_NOSENSOR = 265451093L;
    private static final long CHANGE_OVERRIDE_MIN_ASPECT_RATIO_PORTRAIT_ONLY = 203647190L;

    private final ActivityTaskSupervisor mSupervisor;
    private final ConcurrentHashMap<Integer, Bounds> mStableBounds = new ConcurrentHashMap<>();
    private final ConcurrentHashMap<Integer, Bounds> mMaximizedBounds = new ConcurrentHashMap<>();
    private static final ConcurrentHashMap<String, Boolean> sDesktopCompatApplied = new ConcurrentHashMap<>();

    public static WsaLaunchParamsModifier CreateWsaModifier(Context context) {
        ActivityTaskManagerService atm = (ActivityTaskManagerService) ActivityTaskManager.getService();
        return new WsaLaunchParamsModifier(atm.mTaskSupervisor, context);
    }

    public WsaLaunchParamsModifier(ActivityTaskSupervisor supervisor, Context context) {
        mSupervisor = supervisor;
        Slog.i(TAG, "Registering OpenWSA LaunchParamsModifier");
        supervisor.getLaunchParamsController().registerModifier(this);
    }

    public void updateDisplayBounds(int displayId, Bounds stableBounds, Bounds maximizedBounds) {
        if (stableBounds != null) {
            mStableBounds.put(displayId, stableBounds);
        }
        if (maximizedBounds != null) {
            mMaximizedBounds.put(displayId, maximizedBounds);
        }
    }

    /** Android 17 flushes the per-launch trace after placing a task. Our modifier logs immediately. */
    public void flushLog() {}

    @Override
    public int onCalculate(
            Task task,
            ActivityInfo.WindowLayout layout,
            ActivityRecord activity,
            ActivityRecord source,
            ActivityOptions options,
            ActivityStarter.Request request,
            int phase,
            LaunchParamsController.LaunchParams currentParams,
            LaunchParamsController.LaunchParams outParams) {
        if (phase < 2 /* PHASE_BOUNDS */) {
            relaxDesktopActivityConstraints(activity);
            return RESULT_SKIP;
        }
        relaxDesktopActivityConstraints(activity);
        TaskDisplayArea tda = currentParams != null ? currentParams.mPreferredTaskDisplayArea : null;
        if (tda == null) {
            return RESULT_SKIP;
        }
        int displayId = tda.getDisplayId();
        // Dedicated per-app virtual displays (EMU_display_N, displayId != 0):
        // The virtual display stays fixed at full monitor resolution (zero display hotplugs on resize!),
        // while the task runs in FREEFORM anchored at [0, 0, w, h] from Frame #0 using host-synced bounds!
        if (displayId != 0) {
            relaxDesktopActivityConstraints(activity);
            outParams.set(currentParams);
            Bounds stableB = mStableBounds.get(displayId);
            if (stableB != null && stableB.right > stableB.left && stableB.bottom > stableB.top) {
                outParams.mWindowingMode = WINDOWING_MODE_FREEFORM;
                outParams.mBounds.set(0, 0, stableB.right - stableB.left, stableB.bottom - stableB.top);
            } else {
                outParams.mWindowingMode = WINDOWING_MODE_FREEFORM;
                outParams.mBounds.set(0, 0, 1280, 720);
            }
            return RESULT_CONTINUE;
        }
        Bounds maxB = mMaximizedBounds.get(displayId);
        Bounds stableB = mStableBounds.get(displayId);
        if (maxB == null && stableB == null) {
            return RESULT_SKIP;
        }

        Rect container = new Rect();
        if (maxB != null && maxB.right > maxB.left && maxB.bottom > maxB.top) {
            container.set(maxB.left, maxB.top, maxB.right, maxB.bottom);
        } else if (stableB != null && stableB.right > stableB.left && stableB.bottom > stableB.top) {
            container.set(stableB.left, stableB.top, stableB.right, stableB.bottom);
        } else {
            return RESULT_SKIP;
        }

        outParams.set(currentParams);
        if (outParams.mWindowingMode == WINDOWING_MODE_FREEFORM && !outParams.mBounds.isEmpty()) {
            Rect b = outParams.mBounds;
            int w = Math.min(b.width(), container.width());
            int h = Math.min(b.height(), container.height());
            int left = Math.max(container.left, Math.min(b.left, container.right - w));
            int top = Math.max(container.top, Math.min(b.top, container.bottom - h));
            b.set(left, top, left + w, top + h);
            return RESULT_CONTINUE;
        }
        return RESULT_SKIP;
    }

    private static void relaxDesktopActivityConstraints(ActivityRecord activity) {
        if (activity == null) return;
        try {
            Field infoField = activity.getClass().getField("info");
            Object infoObj = infoField.get(activity);
            if (infoObj instanceof ActivityInfo) {
                ActivityInfo ai = (ActivityInfo) infoObj;
                if ("com.android.systemui".equals(ai.packageName) || "android".equals(ai.packageName)) return;
                applyDesktopOrientationCompatOnce(ai.packageName);
                if (ai.screenOrientation != ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED) {
                    ai.screenOrientation = ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED;
                }
                ai.resizeMode = 2; /* ActivityInfo.RESIZE_MODE_RESIZEABLE */
                try {
                    Field maxAr = ActivityInfo.class.getDeclaredField("mMaxAspectRatio");
                    maxAr.setAccessible(true);
                    maxAr.setFloat(ai, 0f);
                } catch (Throwable ignored) {}
                try {
                    Field minAr = ActivityInfo.class.getDeclaredField("mMinAspectRatio");
                    minAr.setAccessible(true);
                    minAr.setFloat(ai, 0f);
                } catch (Throwable ignored) {}
            }
            // Walk class hierarchy (WindowContainer holds mOrientation in Android 15)
            Class<?> cls = activity.getClass();
            while (cls != null && cls != Object.class) {
                try {
                    Field reqOri = cls.getDeclaredField("mOrientation");
                    reqOri.setAccessible(true);
                    reqOri.setInt(activity, ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED);
                    break;
                } catch (NoSuchFieldException ignored) {
                    cls = cls.getSuperclass();
                }
            }
        } catch (Throwable ignored) {}
    }

    /**
     * Event-driven, zero-polling registration of Android 15 desktop orientation overrides via
     * IPlatformCompat so portrait-locked apps (e.g. Google Lens, camera apps) fill wide desktop
     * windows edge-to-edge on their VERY FIRST launch even if they call setRequestedOrientation(PORTRAIT).
     */
    public static void applyDesktopOrientationCompatBatch(List<String> packageNames) {
        if (packageNames == null || packageNames.isEmpty()) return;
        try {
            IBinder binder = ServiceManager.getService("platform_compat");
            if (binder == null) return;
            Class<?> stubCls = Class.forName("com.android.internal.compat.IPlatformCompat$Stub");
            Object pc = stubCls.getMethod("asInterface", IBinder.class).invoke(null, binder);
            if (pc == null) return;

            Class<?> builderCls = Class.forName("android.app.compat.PackageOverride$Builder");
            Object b = builderCls.getConstructor().newInstance();
            builderCls.getMethod("setEnabled", boolean.class).invoke(b, true);
            Object ov = builderCls.getMethod("build").invoke(b);

            Map<Long, Object> ovMap = new HashMap<>();
            ovMap.put(CHANGE_OVERRIDE_ANY_ORIENTATION, ov);
            ovMap.put(CHANGE_OVERRIDE_UNDEFINED_ORIENTATION_TO_NOSENSOR, ov);
            ovMap.put(CHANGE_OVERRIDE_MIN_ASPECT_RATIO_PORTRAIT_ONLY, ov);

            Class<?> cfgCls = Class.forName("com.android.internal.compat.CompatibilityOverrideConfig");
            Constructor<?> cfgCtor = cfgCls.getConstructor(Map.class);
            Object cfg = cfgCtor.newInstance(ovMap);

            Map<String, Object> byPkg = new HashMap<>(packageNames.size());
            for (String pkg : packageNames) {
                if (pkg == null || pkg.isEmpty()) continue;
                byPkg.put(pkg, cfg);
                sDesktopCompatApplied.put(pkg, Boolean.TRUE);
            }
            Class<?> byPkgCls = Class.forName("com.android.internal.compat.CompatibilityOverridesByPackageConfig");
            Object batch = byPkgCls.getConstructor(Map.class).newInstance(byPkg);
            pc.getClass().getMethod("putAllOverridesOnReleaseBuilds", byPkgCls).invoke(pc, batch);
            Slog.i(TAG, "Applied desktop orientation compat overrides in 1 batch for " + byPkg.size() + " packages");
        } catch (Throwable t) {
            Slog.w(TAG, "applyDesktopOrientationCompatBatch failed: " + t);
        }
    }

    public static void applyDesktopOrientationCompatForce(String packageName) {
        if (packageName == null || packageName.isEmpty()) return;
        sDesktopCompatApplied.remove(packageName);
        applyDesktopOrientationCompatOnce(packageName);
    }

    private static void applyDesktopOrientationCompatOnce(String packageName) {
        if (packageName == null || packageName.isEmpty()) return;
        if (sDesktopCompatApplied.putIfAbsent(packageName, Boolean.TRUE) != null) return;
        try {
            IBinder binder = ServiceManager.getService("platform_compat");
            if (binder == null) {
                sDesktopCompatApplied.remove(packageName);
                return;
            }
            Class<?> stubCls = Class.forName("com.android.internal.compat.IPlatformCompat$Stub");
            Object pc = stubCls.getMethod("asInterface", IBinder.class).invoke(null, binder);
            if (pc == null) return;

            // Preferred on Android 15: putOverridesOnReleaseBuilds(CompatibilityOverrideConfig, String)
            try {
                Class<?> builderCls = Class.forName("android.app.compat.PackageOverride$Builder");
                Object b = builderCls.getConstructor().newInstance();
                builderCls.getMethod("setEnabled", boolean.class).invoke(b, true);
                Object ov = builderCls.getMethod("build").invoke(b);

                Map<Long, Object> ovMap = new HashMap<>();
                ovMap.put(CHANGE_OVERRIDE_ANY_ORIENTATION, ov);
                ovMap.put(CHANGE_OVERRIDE_UNDEFINED_ORIENTATION_TO_NOSENSOR, ov);
                ovMap.put(CHANGE_OVERRIDE_MIN_ASPECT_RATIO_PORTRAIT_ONLY, ov);

                Class<?> cfgCls = Class.forName("com.android.internal.compat.CompatibilityOverrideConfig");
                Constructor<?> ctor = cfgCls.getConstructor(Map.class);
                Object cfg = ctor.newInstance(ovMap);
                Method putM = pc.getClass().getMethod("putOverridesOnReleaseBuilds", cfgCls, String.class);
                putM.invoke(pc, cfg, packageName);
                Slog.i(TAG, "Applied desktop orientation compat overrides for " + packageName);
                return;
            } catch (Throwable ignored) {}

            // Fallback: setOverrides(CompatibilityChangeConfig, String)
            Set<Long> enabled = new HashSet<>();
            enabled.add(CHANGE_OVERRIDE_ANY_ORIENTATION);
            enabled.add(CHANGE_OVERRIDE_UNDEFINED_ORIENTATION_TO_NOSENSOR);
            enabled.add(CHANGE_OVERRIDE_MIN_ASPECT_RATIO_PORTRAIT_ONLY);
            Class<?> innerCls = Class.forName("android.compat.Compatibility$ChangeConfig");
            Object inner = innerCls.getConstructor(Set.class, Set.class)
                    .newInstance(enabled, Collections.emptySet());
            Class<?> cccCls = Class.forName("com.android.internal.compat.CompatibilityChangeConfig");
            Object ccc = cccCls.getConstructor(innerCls).newInstance(inner);
            pc.getClass().getMethod("setOverrides", cccCls, String.class).invoke(pc, ccc, packageName);
            Slog.i(TAG, "Applied desktop orientation compat setOverrides for " + packageName);
        } catch (Throwable t) {
            Slog.w(TAG, "applyDesktopOrientationCompatOnce(" + packageName + ") failed: " + t);
        }
    }
}
