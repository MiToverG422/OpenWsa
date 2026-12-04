package com.android.systemui.keyguard;

import android.app.ActivityOptions;
import android.app.ActivityTaskManager;
import android.app.IActivityTaskManager;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.graphics.Rect;
import android.os.Binder;
import android.os.Bundle;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.Parcel;
import android.os.Process;
import android.os.RemoteException;
import android.os.UserHandle;
import android.util.Slog;
import android.view.IWindowManager;
import android.view.WindowManagerGlobal;

import com.android.internal.policy.IKeyguardDismissCallback;
import com.android.internal.policy.IKeyguardDrawnCallback;
import com.android.internal.policy.IKeyguardExitCallback;
import com.android.internal.policy.IKeyguardService;
import com.android.internal.policy.KeyguardState;
import com.android.internal.policy.IKeyguardStateCallback;
import com.android.internal.widget.LockPatternUtils;

import java.util.concurrent.CopyOnWriteArrayList;

/**
 * Native Android 17 KeyguardService for OpenWSA desktop multi-window environment.
 *
 * Behavior:
 *  - Reads real credential state from Android LockPatternUtils (PIN / Pattern / Password).
 *  - When no lockscreen credential is set (!isSecure), immediately unlocks with zero UI overhead.
 *  - When a credential IS set (isSecure), starts LOCKED on cold boot and locks on host idle-timeout
 *    (all Android app windows closed >= Settings.System.SCREEN_OFF_TIMEOUT), genuinely enforcing
 *    KeyguardStateMonitor & ActivityTaskManager lock state while allowing OpenWsaKeyguardActivity
 *    (showWhenLocked=true) to verify the user's credential via LockSettingsService.
 */
public class KeyguardService extends Service {
    private static final String TAG = "OpenWsaKeyguardService";

    public interface KeyguardStateListener {
        void onKeyguardStateChanged(boolean secure, boolean locked);
    }

    private static volatile KeyguardService sInstance;
    private static volatile Context sAppContext;
    private static volatile boolean sLocked = false;
    private static volatile boolean sBootStateInitialized = false;

    private static final CopyOnWriteArrayList<IKeyguardStateCallback> sStateCallbacks = new CopyOnWriteArrayList<>();
    private static final CopyOnWriteArrayList<IKeyguardDismissCallback> sPendingDismissCallbacks = new CopyOnWriteArrayList<>();
    private static final CopyOnWriteArrayList<KeyguardStateListener> sListeners = new CopyOnWriteArrayList<>();
    private static final Handler sMainHandler = new Handler(Looper.getMainLooper());
    private static final IBinder sDisableToken = new Binder();

    public static void addStateListener(KeyguardStateListener listener) {
        if (listener != null && !sListeners.contains(listener)) {
            sListeners.add(listener);
        }
    }

    public static void removeStateListener(KeyguardStateListener listener) {
        if (listener != null) {
            sListeners.remove(listener);
        }
    }

    public static boolean isDeviceSecure(Context ctx) {
        Context c = (ctx != null) ? ctx : sAppContext;
        if (c == null) {
            return true;
        }
        try {
            LockPatternUtils lpu = new LockPatternUtils(c);
            return lpu.isSecure(0);
        } catch (Throwable t) {
            Slog.w(TAG, "isDeviceSecure query failed: " + t.getMessage());
            return true;
        }
    }

    public static boolean isCurrentlyLocked() {
        if (!sBootStateInitialized && sAppContext != null) {
            initializeBootLockState(sAppContext);
        }
        if (sLocked && !isDeviceSecure(sAppContext)) {
            sLocked = false;
            applySystemLockState(false, "credential_removed");
        }
        return sLocked;
    }

    private static synchronized void initializeBootLockState(Context ctx) {
        if (sBootStateInitialized || ctx == null) {
            return;
        }
        sAppContext = ctx.getApplicationContext();
        boolean secure = isDeviceSecure(sAppContext);
        sLocked = secure;
        sBootStateInitialized = true;
        Slog.i(TAG, "Initialized boot Keyguard state: secure=" + secure + " locked=" + sLocked);
        applySystemLockState(sLocked, "boot_init");
    }

    public static void lockNow(Context ctx, String reason) {
        if (ctx != null) {
            sAppContext = ctx.getApplicationContext();
        }
        boolean secure = isDeviceSecure(sAppContext);
        if (!secure) {
            sLocked = false;
            applySystemLockState(false, reason + "_not_secure");
            notifyListeners(false, false);
            return;
        }
        sLocked = true;
        sBootStateInitialized = true;
        Slog.i(TAG, "Keyguard LOCKED (" + reason + ")");
        applySystemLockState(true, reason);
        notifyListeners(true, true);
    }

    public static void notifyUserUnlocked() {
        boolean secure = isDeviceSecure(sAppContext);
        sLocked = false;
        sBootStateInitialized = true;
        Slog.i(TAG, "Keyguard UNLOCKED by user credential verification (secure=" + secure + ")");
        applySystemLockState(false, "user_unlocked");
        for (IKeyguardDismissCallback cb : sPendingDismissCallbacks) {
            try {
                cb.onDismissSucceeded();
            } catch (Throwable ignored) {
            }
        }
        sPendingDismissCallbacks.clear();
        notifyListeners(secure, false);
    }

    public static void notifyUserCancelled() {
        for (IKeyguardDismissCallback cb : sPendingDismissCallbacks) {
            try {
                cb.onDismissCancelled();
            } catch (Throwable ignored) {
            }
        }
        sPendingDismissCallbacks.clear();
    }

    public static boolean showKeyguardActivity(Context ctx) {
        Context c = (ctx != null) ? ctx : sAppContext;
        if (c == null) {
            return false;
        }
        if (!isDeviceSecure(c)) {
            notifyUserUnlocked();
            return false;
        }
        sLocked = true;
        applySystemLockState(true, "show_keyguard_activity");
        notifyListeners(true, true);
        sMainHandler.post(() -> {
            try {
                Intent intent = new Intent(c, OpenWsaKeyguardActivity.class);
                intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK
                        | Intent.FLAG_ACTIVITY_SINGLE_TOP
                        | Intent.FLAG_ACTIVITY_REORDER_TO_FRONT
                        | Intent.FLAG_ACTIVITY_NO_ANIMATION);
                ActivityOptions opts = ActivityOptions.makeBasic();
                opts.setLaunchBounds(new Rect(0, 0, 640, 460));
                try {
                    opts.setLaunchWindowingMode(5); // WINDOWING_MODE_FREEFORM
                } catch (Throwable ignored) {
                }
                c.startActivityAsUser(intent, opts.toBundle(), UserHandle.CURRENT);
                Slog.i(TAG, "Launched OpenWsaKeyguardActivity (0,0-640x460 fixed freeform)");
            } catch (Throwable t) {
                Slog.e(TAG, "Failed launching OpenWsaKeyguardActivity", t);
            }
        });
        return true;
    }

    private static void notifyListeners(boolean secure, boolean locked) {
        for (KeyguardStateListener l : sListeners) {
            try {
                l.onKeyguardStateChanged(secure, locked);
            } catch (Throwable ignored) {
            }
        }
    }

    private static void applySystemLockState(boolean locked, String reason) {
        try {
            IActivityTaskManager atm = ActivityTaskManager.getService();
            if (atm != null) {
                atm.setLockScreenShown(locked, false);
            }
        } catch (Throwable t) {
            Slog.w(TAG, "setLockScreenShown(" + locked + ") failed (" + reason + "): " + t.getMessage());
        }

        if (!locked) {
            try {
                IWindowManager wm = WindowManagerGlobal.getWindowManagerService();
                if (wm != null) {
                    wm.disableKeyguard(sDisableToken, "OpenWsaDesktopUnlocked", 0);
                }
            } catch (Throwable ignored) {
            }
        } else {
            try {
                IWindowManager wm = WindowManagerGlobal.getWindowManagerService();
                if (wm != null) {
                    wm.reenableKeyguard(sDisableToken, 0);
                }
            } catch (Throwable ignored) {
            }
        }

        for (IKeyguardStateCallback cb : sStateCallbacks) {
            notifySingleCallback(cb, locked);
        }
    }

    private static void notifySingleCallback(IKeyguardStateCallback callback, boolean locked) {
        if (callback == null) {
            return;
        }
        try {
            callback.onShowingStateChanged(locked, 0);
            callback.onSimSecureStateChanged(false);
            callback.onInputRestrictedStateChanged(locked);
            callback.onTrustedChanged(!locked);
        } catch (Throwable e) {
            Slog.w(TAG, "Failed to notify KeyguardStateCallback", e);
        }
    }

    private void syncStateNow(String reason) {
        if (!sBootStateInitialized) {
            initializeBootLockState(this);
        } else {
            boolean locked = isCurrentlyLocked();
            applySystemLockState(locked, reason);
        }
    }

    private final IKeyguardService.Stub mBinder = new IKeyguardService.Stub() {
        @Override
        public boolean onTransact(int code, Parcel data, Parcel reply, int flags) throws RemoteException {
            if (Binder.getCallingUid() != Process.SYSTEM_UID) {
                enforceCallingOrSelfPermission("android.permission.CONTROL_KEYGUARD", "KeyguardService");
            }
            return super.onTransact(code, data, reply, flags);
        }

        @Override
        public void setOccluded(boolean isOccluded) {
            // Handled via OpenWsaKeyguardActivity showWhenLocked window
        }

        @Override
        public void addStateMonitorCallback(IKeyguardStateCallback callback) {
            if (callback == null) {
                return;
            }
            sStateCallbacks.add(callback);
            boolean locked = isCurrentlyLocked();
            notifySingleCallback(callback, locked);
            applySystemLockState(locked, "addStateMonitorCallback");
        }

        @Override
        public void verifyUnlock(IKeyguardExitCallback callback) {
            boolean locked = isCurrentlyLocked();
            if (!locked) {
                applySystemLockState(false, "verifyUnlock_already_unlocked");
                if (callback != null) {
                    try {
                        callback.onKeyguardExitResult(true);
                    } catch (Throwable ignored) {
                    }
                }
                return;
            }
            showKeyguardActivity(KeyguardService.this);
            if (callback != null) {
                try {
                    callback.onKeyguardExitResult(false);
                } catch (Throwable ignored) {
                }
            }
        }

        @Override
        public void dismiss(IKeyguardDismissCallback callback, CharSequence message) {
            if (!isCurrentlyLocked()) {
                applySystemLockState(false, "dismiss_already_unlocked");
                if (callback != null) {
                    try {
                        callback.onDismissSucceeded();
                    } catch (Throwable ignored) {
                    }
                }
                return;
            }
            if (callback != null) {
                sPendingDismissCallbacks.add(callback);
            }
            showKeyguardActivity(KeyguardService.this);
        }

        @Override
        public void onDreamingStarted() {}

        @Override
        public void onDreamingStopped() {
            syncStateNow("onDreamingStopped");
        }

        @Override
        public void onStartedGoingToSleep(int pmSleepReason) {}

        @Override
        public void onFinishedGoingToSleep(int pmSleepReason, boolean cameraGestureTriggered) {}

        @Override
        public void onStartedWakingUp(int pmWakeReason, boolean cameraGestureTriggered) {
            syncStateNow("onStartedWakingUp");
        }

        @Override
        public void onFinishedWakingUp() {
            syncStateNow("onFinishedWakingUp");
        }

        @Override
        public void onScreenTurningOn(int reason, IKeyguardDrawnCallback callback) {
            syncStateNow("onScreenTurningOn");
            if (callback != null) {
                try {
                    callback.onDrawn();
                } catch (Throwable e) {
                    Slog.w(TAG, "onScreenTurningOn onDrawn failed", e);
                }
            }
        }

        @Override
        public void restoreKeyguardState(KeyguardState state, IKeyguardStateCallback monitor,
                                         IKeyguardDrawnCallback drawn, boolean pendingLock, Bundle options) {
            if (pendingLock) {
                lockNow(KeyguardService.this, "restore_timeout");
            }
            syncStateNow("restoreKeyguardState");
            addStateMonitorCallback(monitor);
            if (drawn != null) {
                onScreenTurningOn(IKeyguardService.SCREEN_TURNING_ON_REASON_UNKNOWN, drawn);
            }
        }

        @Override
        public void onScreenTurnedOn() {
            syncStateNow("onScreenTurnedOn");
        }

        @Override
        public void onScreenTurningOff() {}

        @Override
        public void onScreenTurnedOff() {}

        @Override
        public void setKeyguardEnabled(boolean enabled) {
            if (!enabled) {
                applySystemLockState(false, "setKeyguardEnabled_false");
            } else {
                syncStateNow("setKeyguardEnabled_true");
            }
        }

        @Override
        public void onSystemReady() {
            Slog.i(TAG, "onSystemReady()");
            syncStateNow("onSystemReady");
        }

        @Override
        public void doKeyguardTimeout(Bundle options) {
            // Desktop auto-lock is driven cleanly when all app windows close >= SCREEN_OFF_TIMEOUT.
            // Do not spuriously lock while user has active desktop windows open.
            syncStateNow("doKeyguardTimeout");
        }

        @Override
        public void setSwitchingUser(boolean switching) {}

        @Override
        public void setCurrentUser(int userId) {
            syncStateNow("setCurrentUser");
        }

        @Override
        public void onBootCompleted() {
            Slog.i(TAG, "onBootCompleted()");
            syncStateNow("onBootCompleted");
        }

        @Override
        public void startKeyguardExitAnimation(long startTime, long fadeoutDuration) {
            if (!isCurrentlyLocked()) {
                applySystemLockState(false, "startKeyguardExitAnimation");
            }
        }

        @Override
        public void onShortPowerPressedGoHome() {}

        @Override
        public void dismissKeyguardToLaunch(Intent intentToLaunch) {
            if (isCurrentlyLocked()) {
                showKeyguardActivity(KeyguardService.this);
            } else {
                applySystemLockState(false, "dismissKeyguardToLaunch");
            }
        }

        @Override
        public void onSystemKeyPressed(int keycode) {}

        @Override
        public void showDismissibleKeyguard() {
            syncStateNow("showDismissibleKeyguard");
        }
    };

    @Override
    public void onCreate() {
        super.onCreate();
        sInstance = this;
        sAppContext = getApplicationContext();
        Slog.i(TAG, "OpenWsa KeyguardService created");
        initializeBootLockState(this);
    }

    @Override
    public IBinder onBind(Intent intent) {
        sInstance = this;
        sAppContext = getApplicationContext();
        syncStateNow("onBind");
        return mBinder;
    }
}
