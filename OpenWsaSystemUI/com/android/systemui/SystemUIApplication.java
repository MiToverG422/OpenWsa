package com.android.systemui;

import android.app.Application;
import android.os.BaseBundle;
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Slog;

import com.android.systemui.openwsa.OpenWsaCoreChannels;
import com.android.systemui.openwsa.OpenWsaShellManager;
import com.android.systemui.openwsa.OpenWsaStatusBar;
import com.android.systemui.openwsa.OpenWsaSysUiBridge;
import com.android.systemui.openwsa.OpenWsaThemeController;
import com.android.systemui.openwsa.OpenWsaVolumeController;
import com.android.wm.shell.ShellTaskOrganizer;

/**
 * Clean, zero-Dagger, 100% open-source SystemUIApplication for OpenWSA.
 * Uses direct AF_VSOCK channels (libopenwsa_vsock.so) with ZERO Microsoft RCM / SystemApp / UserApp dependencies.
 */
public class SystemUIApplication extends Application {
    private static final String TAG = "OpenWsaSystemUI";

    private static volatile SystemUIApplication sInstance;
    private volatile boolean mStarted;

    private HandlerThread mShellThread;
    private ShellTaskOrganizer mShellTaskOrganizer;
    private OpenWsaShellManager mShellManager;
    private volatile OpenWsaCoreChannels mCoreChannels;
    private OpenWsaStatusBar mStatusBar;
    private OpenWsaThemeController mThemeController;
    private OpenWsaVolumeController mVolumeController;
    private OpenWsaSysUiBridge mBridge;

    public static SystemUIApplication getInstance() {
        return sInstance;
    }

    @Override
    public void onCreate() {
        super.onCreate();
        sInstance = this;
        Slog.i(TAG, "OpenWsaSystemUI on Android " + android.os.Build.VERSION.RELEASE);
    }

    public synchronized void startServicesIfNeeded() {
        if (mStarted) {
            return;
        }
        mStarted = true;
        final long t0 = System.currentTimeMillis();
        Slog.i(TAG, "Starting OpenWsaSystemUI open-source core components...");

        // 1. Register minimal desktop IStatusBar + Toast router
        mStatusBar = new OpenWsaStatusBar();
        mStatusBar.register();

        // 2. Start direct AF_VSOCK core channels (Settings, Intents, Apps, Clipboard, Notification)
        try {
            mCoreChannels = new OpenWsaCoreChannels(this);
            mStatusBar.setNotificationHandler(mCoreChannels);
            mCoreChannels.startAll();
        } catch (Throwable t) {
            Slog.e(TAG, "Failed to start OpenWsaCoreChannels", t);
        }

        // 3. Start ShellTaskOrganizer + OpenWsaShellManager (direct AF_VSOCK "Shell" windowing)
        try {
            mShellThread = new HandlerThread("OpenWsaShellMain");
            mShellThread.start();
            Handler shellHandler = new Handler(mShellThread.getLooper());
            mShellTaskOrganizer = new ShellTaskOrganizer(shellHandler::post);
            mShellManager = new OpenWsaShellManager(this, mShellTaskOrganizer);
            mShellTaskOrganizer.registerAndStart(mShellManager);
            Slog.i(TAG, "OpenWsaShellManager & ShellTaskOrganizer active");
        } catch (Throwable t) {
            Slog.e(TAG, "Failed to start OpenWsaShellManager / ShellTaskOrganizer", t);
        }

        // 4. Start OpenWSA Material You Theme Controller + Bidirectional Volume Controller
        try {
            mThemeController = new OpenWsaThemeController(this);
            mThemeController.initDefault();

            mVolumeController = new OpenWsaVolumeController(this);
            mBridge = new OpenWsaSysUiBridge(this, mThemeController, mVolumeController);
            mVolumeController.start(mBridge);
            mBridge.start();
        } catch (Throwable t) {
            Slog.e(TAG, "Failed to start OpenWsa bridges", t);
        }

        Slog.i(TAG, "OpenWsaSystemUI core ready in " + (System.currentTimeMillis() - t0) + "ms");
    }

    public OpenWsaCoreChannels getCoreChannels() {
        return mCoreChannels;
    }

    public OpenWsaThemeController getThemeController() {
        return mThemeController;
    }

    public OpenWsaVolumeController getVolumeController() {
        return mVolumeController;
    }
}
