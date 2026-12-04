package com.android.systemui.openwsa;

import android.app.ITransientNotificationCallback;
import android.content.ComponentName;
import android.graphics.drawable.Icon;
import android.hardware.biometrics.IBiometricContextListener;
import android.hardware.biometrics.IBiometricSysuiReceiver;
import android.hardware.biometrics.PromptInfo;
import android.hardware.fingerprint.IUdfpsRefreshRateRequestCallback;
import android.media.INearbyMediaDevicesProvider;
import android.media.MediaRoute2Info;
import android.os.Bundle;
import android.os.IBinder;
import android.os.ParcelFileDescriptor;
import android.os.RemoteException;
import android.os.ServiceManager;
import android.os.UserHandle;
import android.util.Slog;
import android.view.KeyEvent;

import com.android.internal.statusbar.IAddTileResultCallback;
import com.android.internal.statusbar.IStatusBar;
import com.android.internal.statusbar.IStatusBarService;
import com.android.internal.statusbar.IUndoMediaTransferCallback;
import com.android.internal.statusbar.LetterboxDetails;
import com.android.internal.statusbar.StatusBarIcon;
import com.android.internal.view.AppearanceRegion;

import java.util.Objects;
import java.util.Random;

/**
 * Minimal desktop IStatusBar.Stub for OpenWSA (Android 17 API 37).
 * Replaces mobile AOSP StatusBar + CommandQueue + Shade + QS + WsaToastUI:
 *   - Registers with StatusBarManagerService so system_server is happy.
 *   - Forwards Android Toasts directly to OpenWsaCoreChannels (direct AF_VSOCK Notification).
 *   - Hooks BiometricPrompt showAuthenticationDialog/hideAuthenticationDialog for Windows Hello.
 */
public final class OpenWsaStatusBar extends IStatusBar.Stub {
    private static final String TAG = "OpenWsaStatusBar";
    private static final int SHORT_DURATION_MS = 4000;
    private static final int LONG_DURATION_MS = 7000;

    public interface AuthPromptListener {
        void onShowAuthDialog(long requestId, PromptInfo promptInfo, IBiometricSysuiReceiver receiver, String opPackageName);
        void onHideAuthDialog(long requestId);
    }

    private final int mToastNotificationId = new Random().nextInt(10000);
    private volatile OpenWsaCoreChannels mNotificationHandler;
    private volatile AuthPromptListener mAuthListener;

    private final Object mToastLock = new Object();
    private String mCurrentToastPkg;
    private IBinder mCurrentToastToken;
    private ITransientNotificationCallback mCurrentToastCallback;

    public void setNotificationHandler(OpenWsaCoreChannels handler) {
        mNotificationHandler = handler;
    }

    public void setAuthPromptListener(AuthPromptListener listener) {
        mAuthListener = listener;
    }

    public void register() {
        try {
            IBinder b = ServiceManager.waitForService("statusbar");
            IStatusBarService svc = IStatusBarService.Stub.asInterface(b);
            if (svc != null) {
                svc.registerStatusBar(this);
                Slog.i(TAG, "Registered OpenWsaStatusBar with StatusBarManagerService");
            } else {
                Slog.e(TAG, "IStatusBarService is null");
            }
        } catch (Throwable t) {
            Slog.e(TAG, "Failed to registerStatusBar", t);
        }
    }

    // ------------------------------------------------------------------
    // Toast -> Windows NotificationRedirectionHandler (100% WsaToastUI parity)
    // ------------------------------------------------------------------

    @Override
    public void showToast(int uid, String packageName, IBinder token, CharSequence text,
                          IBinder windowToken, int duration, ITransientNotificationCallback callback, int displayId) {
        synchronized (mToastLock) {
            if (mCurrentToastToken != null) {
                hideCurrentToastLocked();
            }
            OpenWsaCoreChannels nrh = mNotificationHandler;
            if (nrh == null) {
                Slog.w(TAG, "showToast prior to OpenWsaCoreChannels ready: " + packageName);
                return;
            }
            mCurrentToastPkg = packageName;
            mCurrentToastToken = token;
            mCurrentToastCallback = callback;
            int durationMs = (duration == 1) ? LONG_DURATION_MS : SHORT_DURATION_MS;
            String tag = (token != null) ? token.toString() : "toast";
            String msg = (text != null) ? text.toString() : "";
            try {
                nrh.sendNotificationForToast(packageName, msg, durationMs, mToastNotificationId, tag);
            } catch (Throwable t) {
                Slog.w(TAG, "sendNotificationForToast failed for " + packageName, t);
            }
            if (callback != null) {
                try {
                    callback.onToastShown();
                } catch (Throwable ignored) {
                }
            }
        }
    }

    @Override
    public void hideToast(String packageName, IBinder token) {
        synchronized (mToastLock) {
            if (Objects.equals(packageName, mCurrentToastPkg) && Objects.equals(token, mCurrentToastToken)) {
                hideCurrentToastLocked();
            }
        }
    }

    private void hideCurrentToastLocked() {
        OpenWsaCoreChannels nrh = mNotificationHandler;
        if (nrh != null && mCurrentToastToken != null) {
            try {
                nrh.sendNotificationRemoved(mToastNotificationId, mCurrentToastPkg, mCurrentToastToken.toString());
            } catch (Throwable ignored) {
            }
        }
        if (mCurrentToastCallback != null) {
            try {
                mCurrentToastCallback.onToastHidden();
            } catch (Throwable ignored) {
            }
        }
        mCurrentToastPkg = null;
        mCurrentToastToken = null;
        mCurrentToastCallback = null;
    }

    // ------------------------------------------------------------------
    // BiometricPrompt / Windows Hello bridge hooks (Phase 4)
    // ------------------------------------------------------------------

    @Override
    public void showAuthenticationDialog(PromptInfo promptInfo, IBiometricSysuiReceiver receiver,
                                         int[] sensorIds, boolean credentialAllowed, boolean requireConfirmation,
                                         int userId, long operationId, String opPackageName, long requestId) {
        Slog.i(TAG, "showAuthenticationDialog reqId=" + requestId + " pkg=" + opPackageName);
        AuthPromptListener l = mAuthListener;
        if (l != null) {
            l.onShowAuthDialog(requestId, promptInfo, receiver, opPackageName);
        } else if (receiver != null) {
            try {
                // REASON_USER_CANCELED = 3
                receiver.onDialogDismissed(3, null);
            } catch (Throwable ignored) {
            }
        }
    }

    @Override
    public void hideAuthenticationDialog(long requestId) {
        AuthPromptListener l = mAuthListener;
        if (l != null) {
            l.onHideAuthDialog(requestId);
        }
    }

    // ------------------------------------------------------------------
    // Clean desktop no-ops for mobile status bar / QS / nav bar callbacks
    // ------------------------------------------------------------------

    @Override public void setIcon(String slot, StatusBarIcon icon) {}
    @Override public void removeIcon(String slot) {}
    @Override public void disable(int displayId, int state1, int state2) {}
    @Override public void animateExpandNotificationsPanel() {}
    @Override public void animateExpandSettingsPanel(String subPanel) {}
    @Override public void animateCollapsePanels() {}
    @Override public void showWirelessChargingAnimation(int batteryLevel) {}
    @Override public void setImeWindowStatus(int displayId, int vis, int backDisposition, boolean showImeSwitcher) {}
    @Override public void setWindowState(int displayId, int window, int state) {}
    @Override public void showRecentApps(boolean triggeredFromAltTab) {}
    @Override public void hideRecentApps(boolean triggeredFromAltTab, boolean triggeredFromHomeKey) {}
    @Override public void toggleRecentApps() {}
    @Override public void toggleTaskbar() {}
    @Override public void toggleSplitScreen() {}
    @Override public void preloadRecentApps() {}
    @Override public void cancelPreloadRecentApps() {}
    @Override public void showScreenPinningRequest(int taskId) {}
    @Override public void confirmImmersivePrompt() {}
    @Override public void immersiveModeChanged(int rootDisplayAreaId, boolean isImmersiveMode, int displayId) {}
    @Override public void appTransitionPending(int displayId) {}
    @Override public void appTransitionCancelled(int displayId) {}
    @Override public void appTransitionStarting(int displayId, long statusBarAnimationsStartTime, long statusBarAnimationsDuration) {}
    @Override public void appTransitionFinished(int displayId) {}
    @Override public void showAssistDisclosure() {}
    @Override public void startAssist(Bundle args) {}
    @Override public void onCameraLaunchGestureDetected(int source) {}
    @Override public void onEmergencyActionLaunchGestureDetected() {}
    @Override public void showPictureInPictureMenu() {}
    @Override public void showGlobalActionsMenu() {}
    @Override public void onProposedRotationChanged(int rotation, boolean isValid) {}
    @Override public void setTopAppHidesStatusBar(boolean hidesStatusBar) {}
    @Override public void addQsTile(ComponentName tile) {}
    @Override public void addQsTileToFrontOrEnd(ComponentName tile, boolean end) {}
    @Override public void remQsTile(ComponentName tile) {}
    @Override public void setQsTiles(String[] tiles) {}
    @Override public void clickQsTile(ComponentName tile) {}
    @Override public void handleSystemKey(KeyEvent key) {}
    @Override public void showPinningEnterExitToast(boolean entering) {}
    @Override public void showPinningEscapeToast() {}
    @Override public void showShutdownUi(boolean isReboot, String reason) {}
    @Override public void onBiometricAuthenticated(int modality) {}
    @Override public void onBiometricHelp(int modality, String message) {}
    @Override public void onBiometricError(int modality, int error, int vendorCode) {}
    @Override public void setUdfpsRefreshRateCallback(IUdfpsRefreshRateRequestCallback callback) {}
    @Override public void setBiometicContextListener(IBiometricContextListener listener) {}
    @Override public void onDisplayAddSystemDecorations(int displayId) {}
    @Override public void onDisplayRemoveSystemDecorations(int displayId) {}
    @Override public void disableForAllDisplays(com.android.internal.statusbar.DisableStates states) {}
    @Override public void onWalletLaunchGestureDetected() {}
    @Override public void showOrHideGlobalActionsMenu() {}
    @Override public void onDisplayInfoChanged() {}
    @Override public void onConfigurationChanged() {}
    @Override public void startMotionCuesSession(ComponentName component, int userId, android.app.motioncues.MotionCuesSettings settings) {}
    @Override public void endMotionCuesSession() {}
    @Override public void onSystemBarAttributesChanged(int displayId, int appearance, AppearanceRegion[] appearanceRegions, boolean navbarColorManagedByIme, int behavior, int requestedVisibleTypes, String packageName, LetterboxDetails[] letterboxDetails) {}
    @Override public void showTransient(int displayId, int types, boolean isGestureOnSystemBar) {}
    @Override public void abortTransient(int displayId, int types) {}
    @Override public void showInattentiveSleepWarning() {}
    @Override public void dismissInattentiveSleepWarning(boolean animated) {}
    @Override public void startTracing() {}
    @Override public void stopTracing() {}
    @Override public void suppressAmbientDisplay(boolean suppress) {}
    @Override public void requestMagnificationConnection(boolean connect) {}
    @Override public void passThroughShellCommand(String[] args, ParcelFileDescriptor pfd) {}
    @Override public void setNavigationBarLumaSamplingEnabled(int displayId, boolean enable) {}
    @Override public void runGcForTest() { System.gc(); }
    @Override public void requestTileServiceListeningState(ComponentName componentName) {}
    @Override public void requestAddTile(int callingUid, ComponentName componentName, CharSequence appName, CharSequence label, Icon icon, IAddTileResultCallback callback) {}
    @Override public void cancelRequestAddTile(String packageName) {}
    @Override public void updateMediaTapToTransferSenderDisplay(int displayState, MediaRoute2Info routeInfo, IUndoMediaTransferCallback undoCallback) {}
    @Override public void updateMediaTapToTransferReceiverDisplay(int displayState, MediaRoute2Info routeInfo, Icon appIcon, CharSequence appName) {}
    @Override public void registerNearbyMediaDevicesProvider(INearbyMediaDevicesProvider provider) {}
    @Override public void unregisterNearbyMediaDevicesProvider(INearbyMediaDevicesProvider provider) {}
    @Override public void dumpProto(String[] args, ParcelFileDescriptor pfd) {}
    @Override public void showRearDisplayDialog(int currentBaseState) {}
    @Override public void moveFocusedTaskToFullscreen(int displayId) {}
    @Override public void moveFocusedTaskToStageSplit(int displayId, boolean leftOrTop) {}
    @Override public void setSplitscreenFocus(boolean leftOrTop) {}
    @Override public void moveFocusedTaskToDesktop(int displayId) {}
    @Override public void showMediaOutputSwitcher(String packageName, UserHandle userHandle, android.media.session.MediaSession.Token token) {}
    @Override public void toggleKeyboardShortcutsMenu(int deviceId) {}
    @Override public void dismissKeyboardShortcutsMenu() {}
    @Override public void toggleNotificationsPanel() {}
}
