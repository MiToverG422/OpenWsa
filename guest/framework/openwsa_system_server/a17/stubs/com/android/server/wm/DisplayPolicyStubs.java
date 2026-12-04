package com.android.server.wm;

class ImeContainer {}
class TaskDisplayArea { public int getDisplayId() { throw new UnsupportedOperationException(); } }
class DisplayContent {}
class RootDisplayArea {}
class DisplayAreaPolicy {
    interface Provider {
        DisplayAreaPolicy instantiate(WindowManagerService wm, DisplayContent dc, RootDisplayArea root, ImeContainer ime);
    }
    static class DefaultProvider implements Provider {
        public DisplayAreaPolicy instantiate(WindowManagerService wm, DisplayContent dc, RootDisplayArea root, ImeContainer ime) {
            throw new UnsupportedOperationException();
        }
    }
}
