package com.android.systemui;

import android.app.Service;
import android.content.Intent;
import android.os.Debug;
import android.os.IBinder;
import android.util.Slog;

import java.io.FileDescriptor;
import java.io.PrintWriter;

/**
 * Main SystemUIService started by system_server at boot.
 */
public class SystemUIService extends Service {
    private static final String TAG = "OpenWsaSystemUIService";

    @Override
    public void onCreate() {
        super.onCreate();
        Slog.i(TAG, "SystemUIService.onCreate()");
        SystemUIApplication app = (SystemUIApplication) getApplication();
        if (app != null) {
            app.startServicesIfNeeded();
        }
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        return START_STICKY;
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }

    @Override
    protected void dump(FileDescriptor fd, PrintWriter pw, String[] args) {
        pw.println("OpenWsaSystemUI Android " + android.os.Build.VERSION.RELEASE);
        pw.println("  PSS KB: " + Debug.getPss());
        SystemUIApplication app = (SystemUIApplication) getApplication();
        if (app != null && app.getThemeController() != null) {
            pw.println("  Theme Accent: #" + app.getThemeController().getCurrentAccentHex()
                    + " dark=" + app.getThemeController().isDarkMode());
        }
        if (app != null && app.getVolumeController() != null) {
            pw.println("  Volume: " + app.getVolumeController().getMusicVolumePercent()
                    + "% muted=" + app.getVolumeController().isMusicMuted());
        }
    }
}
