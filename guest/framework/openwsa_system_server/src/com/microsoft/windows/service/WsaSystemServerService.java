package com.microsoft.windows.service;

import android.content.Context;
import android.os.ServiceManager;
import android.util.Slog;
import com.android.server.wm.WsaLaunchParamsModifier;

/**
 * OpenWSA clean-room open-source SystemServer binder service for display bounds synchronization.
 */
public class WsaSystemServerService extends IWsaSystemServer.Stub {
    private static final String TAG = "OpenWsaSystemServer";
    private final WsaLaunchParamsModifier mLaunchModifier;
    private final Context mContext;

    public WsaSystemServerService(Context context, WsaLaunchParamsModifier launchModifier) {
        mLaunchModifier = launchModifier;
        mContext = context;
        ServiceManager.addService(IWsaSystemServer.class.getName(), this);
        Slog.i(TAG, "OpenWSA system server bounds service registered");
    }

    @Override
    public void updateDisplayBounds(int displayId, Bounds stableBounds, Bounds maximizedBounds) {
        mContext.enforceCallingOrSelfPermission("android.permission.MANAGE_ACTIVITY_TASKS",
                "Changing OpenWsa display bounds requires a task manager");
        if (mLaunchModifier != null) {
            mLaunchModifier.updateDisplayBounds(displayId, stableBounds, maximizedBounds);
        }
    }
}
