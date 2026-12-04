package com.microsoft.windows.service;

import android.content.Context;
import com.android.server.adb.WsaBridge;

/** Device-specific window management and host control for the native OpenWsa guest. */
public final class WsaNativeSystemService extends WsaSystemService {
    private final Context context;

    public WsaNativeSystemService(Context context) {
        super(context);
        this.context = context;
    }

    @Override
    public void onBootPhase(int phase) {
        super.onBootPhase(phase);
        if (phase == PHASE_THIRD_PARTY_APPS_CAN_START) {
            WsaBridge.startNative(context);
            new com.android.server.adb.NativeInputServer(context).start();
            try {
                new NativeTaskMonitor(context).start();
            } catch (ReflectiveOperationException | RuntimeException e) {
                android.util.Log.e("OpenWsaSystemService", "Task monitor unavailable", e);
            }
        }
    }
}
