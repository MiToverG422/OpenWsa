package com.android.server.wm;

/** Keep Android 17's trusted-display and IME hierarchy. OpenWsa's launch
 * modifier applies the Windows task bounds after display area selection. */
public final class WsaDisplayAreaPolicyProvider implements DisplayAreaPolicy.Provider {
    @Override
    public DisplayAreaPolicy instantiate(WindowManagerService wm, DisplayContent display,
                                         RootDisplayArea root, ImeContainer ime) {
        return new DisplayAreaPolicy.DefaultProvider().instantiate(wm, display, root, ime);
    }
}
