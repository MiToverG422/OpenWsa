package com.android.systemui.openwsa;

import android.content.Context;
import android.hardware.display.DisplayManager;
import android.hardware.input.InputManager;
import android.os.SystemClock;
import android.util.Slog;
import android.view.Display;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;

import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.ConcurrentHashMap;

/**
 * Clean-room open-source UserInput handler for OpenWSA (zero librcm.so, zero UserApp.apk).
 *
 * Connects directly over AF_VSOCK channel "UserInput" to OpenWsaDeviceHost RcmServer and injects
 * Mouse (hover, wheel scroll, right/middle click), Multi-Touch / Left-button touch-emulated drag,
 * and fallback Keyboard events directly onto the exact target Android displayId via InputManager.
 */
public final class OpenWsaInputHandler {
    private static final String TAG = "OpenWsaInput";
    private static final int INJECT_MODE_ASYNC = 0; // InputManager.INJECT_INPUT_EVENT_MODE_ASYNC

    private final Context mContext;
    private final DisplayManager mDisplayManager;
    private final InputManager mInputManager;
    private final OpenWsaVsockChannel mChannel;
    private final boolean mHostRelay;
    private final java.util.function.IntUnaryOperator mTaskDisplay;

    // Maps 64-bit physical wsaDisplayId -> Android logical displayId
    private final ConcurrentHashMap<Long, Integer> mDispMap = new ConcurrentHashMap<>();
    // Per-display active downTime for touch & mouse button streams
    private final ConcurrentHashMap<Integer, Long> mTouchDownTime = new ConcurrentHashMap<>();
    private final ConcurrentHashMap<Integer, Long> mMouseDownTime = new ConcurrentHashMap<>();

    private Method mInjectMethod;
    private Method mSetDisplayIdMethod;
    private Method mSetActionButtonMethod;
    private Method mGetAddressMethod;
    private Method mGetUniqueIdMethod;
    private Method mKeyDisplayMethod;

    public OpenWsaInputHandler(Context context) {
        this(context, null);
    }

    public OpenWsaInputHandler(Context context, java.util.function.IntUnaryOperator taskDisplay) {
        mTaskDisplay = taskDisplay;
        mHostRelay = taskDisplay != null;
        mContext = context;
        mDisplayManager = (DisplayManager) context.getSystemService(Context.DISPLAY_SERVICE);
        mInputManager = (InputManager) context.getSystemService(Context.INPUT_SERVICE);
        initReflection();
        refreshDisplayMap();

        if (mDisplayManager != null) {
            mDisplayManager.registerDisplayListener(new DisplayManager.DisplayListener() {
                public void onDisplayAdded(int displayId) { refreshDisplayMap(); }
                public void onDisplayRemoved(int displayId) { refreshDisplayMap(); }
                public void onDisplayChanged(int displayId) { refreshDisplayMap(); }
                public void onDisplayConnected(int displayId) { refreshDisplayMap(); }
                public void onDisplayDisconnected(int displayId) { refreshDisplayMap(); }
            }, mHostRelay ? new android.os.Handler(context.getMainLooper()) : null);
        }

        mChannel = mHostRelay ? null : new OpenWsaVsockChannel("UserInput", new OpenWsaVsockChannel.MessageListener() {
            @Override
            public void onConnected(OpenWsaVsockChannel ch) {
                Slog.i(TAG, "Connected direct AF_VSOCK channel 'UserInput' (mouse/touch/wheel active)");
                refreshDisplayMap();
            }

            @Override
            public void onMessage(OpenWsaVsockChannel ch, OpenWsaProto.ApiMsg msg) {
                byte[] reply = handleUserInput(msg);
                if (reply != null) ch.sendReply(msg.callId, 0, reply);
            }
        });
    }

    public void start() {
        if (mChannel != null) mChannel.start();
    }

    public void stop() {
        if (mChannel != null) mChannel.stop();
    }

    private void initReflection() {
        try {
            mInjectMethod = InputManager.class.getMethod("injectInputEvent", android.view.InputEvent.class, int.class);
        } catch (Throwable t) {
            Slog.e(TAG, "Failed to resolve InputManager.injectInputEvent", t);
        }
        try {
            mSetDisplayIdMethod = MotionEvent.class.getMethod("setDisplayId", int.class);
        } catch (Throwable t) {
            Slog.w(TAG, "MotionEvent.setDisplayId unavailable", t);
        }
        try {
            mSetActionButtonMethod = MotionEvent.class.getMethod("setActionButton", int.class);
        } catch (Throwable ignored) {}
        try {
            mGetAddressMethod = Display.class.getMethod("getAddress");
        } catch (Throwable ignored) {}
        if (mHostRelay) {
            try {
                mGetUniqueIdMethod = Display.class.getMethod("getUniqueId");
                mKeyDisplayMethod = KeyEvent.class.getMethod("setDisplayId", int.class);
            } catch (NoSuchMethodException ignored) {}
        }
    }

    public void refreshDisplayMap() {
        if (mDisplayManager == null) return;
        try {
            Display[] displays = mDisplayManager.getDisplays();
            if (displays == null) return;
            for (Display d : displays) {
                if (d == null) continue;
                int id = d.getDisplayId();
                long phys = extractPhysicalDisplayId(d);
                if (phys != 0L) {
                    mDispMap.put(phys, id);
                }
            }
        } catch (Throwable t) {
            Slog.w(TAG, "refreshDisplayMap err", t);
        }
    }

    public long extractPhysicalDisplayId(Display d) {
        if (d != null && mGetUniqueIdMethod != null) {
            try {
                String unique = (String) mGetUniqueIdMethod.invoke(d);
                if (unique != null && unique.startsWith("local:")) {
                    return Long.parseUnsignedLong(unique.substring(6));
                }
            } catch (ReflectiveOperationException | NumberFormatException ignored) {}
        }
        if (d == null || mGetAddressMethod == null) return 0L;
        try {
            Object addr = mGetAddressMethod.invoke(d);
            if (addr != null) {
                Method getPhys = addr.getClass().getMethod("getPhysicalDisplayId");
                Object res = getPhys.invoke(addr);
                if (res instanceof Long) {
                    return (Long) res;
                }
            }
        } catch (Throwable ignored) {}
        return 0L;
    }

    public int resolveAndroidDisplayId(long wsaDispId) {
        if (mHostRelay) {
            // Only dispatch pointer events to the physical display assigned to this app.
            Integer id = mDispMap.get(wsaDispId);
            Display target = id == null || mDisplayManager == null ? null : mDisplayManager.getDisplay(id);
            return target != null && id > 0 && extractPhysicalDisplayId(target) == wsaDispId ? id : -1;
        }
        if (wsaDispId == 0L || wsaDispId == 100L) return Display.DEFAULT_DISPLAY;
        Integer cached = mDispMap.get(wsaDispId);
        if (cached != null) return cached;
        refreshDisplayMap();
        cached = mDispMap.get(wsaDispId);
        if (cached != null) return cached;
        if (wsaDispId > 100L && wsaDispId < 132L) {
            return (int) (wsaDispId - 100L);
        }
        return Display.DEFAULT_DISPLAY;
    }

    private void inject(android.view.InputEvent ev, int androidDisplayId) {
        if (ev == null || mInputManager == null || mInjectMethod == null) return;
        if (mHostRelay && ev instanceof MotionEvent && (androidDisplayId <= 0 || mSetDisplayIdMethod == null)) return;
        try {
            if (ev instanceof MotionEvent && mSetDisplayIdMethod != null) {
                mSetDisplayIdMethod.invoke(ev, androidDisplayId);
            }
            if (mHostRelay && ev instanceof KeyEvent) {
                if (mKeyDisplayMethod == null || androidDisplayId < 0) return;
                mKeyDisplayMethod.invoke(ev, androidDisplayId);
            }
            mInjectMethod.invoke(mInputManager, ev, INJECT_MODE_ASYNC);
        } catch (Throwable t) {
            Slog.w(TAG, "injectInputEvent failed disp=" + androidDisplayId + ": " + t.getMessage());
        }
    }

    public byte[] handleUserInput(OpenWsaProto.ApiMsg msg) {
        if (msg.isReply || msg.payload == null) return null;
        List<OpenWsaProto.Field> fields = OpenWsaProto.parse(msg.payload);
        int msgType = (int) OpenWsaProto.getVarint(fields, 1, 0);

        try {
            if (msgType == 1) { // MouseMessage in field 2
                byte[] sub = OpenWsaProto.getBytes(fields, 2);
                if (sub != null) handleMouse(sub);
            } else if (msgType == 2) { // TouchMessage in field 3
                byte[] sub = OpenWsaProto.getBytes(fields, 3);
                if (sub != null) handleTouch(sub);
            } else if (msgType == 3) { // KeyboardMessage in field 4
                byte[] sub = OpenWsaProto.getBytes(fields, 4);
                if (sub != null) handleKeyboard(sub);
            }
        } catch (Throwable t) {
            Slog.w(TAG, "handleUserInput err type=" + msgType, t);
        }

        return new OpenWsaProto.Writer().tagVarint(1, msgType).toByteArray();
    }

    private static int parseMetaState(byte[] modBytes) {
        if (modBytes == null) return 0;
        int meta = 0;
        List<OpenWsaProto.Field> mf = OpenWsaProto.parse(modBytes);
        if (OpenWsaProto.getVarint(mf, 1, 0) != 0) meta |= KeyEvent.META_CTRL_ON | KeyEvent.META_CTRL_LEFT_ON;
        if (OpenWsaProto.getVarint(mf, 2, 0) != 0) meta |= KeyEvent.META_SHIFT_ON | KeyEvent.META_SHIFT_LEFT_ON;
        if (OpenWsaProto.getVarint(mf, 3, 0) != 0) meta |= KeyEvent.META_ALT_ON | KeyEvent.META_ALT_LEFT_ON;
        if (OpenWsaProto.getVarint(mf, 4, 0) != 0) meta |= KeyEvent.META_CAPS_LOCK_ON;
        if (OpenWsaProto.getVarint(mf, 5, 0) != 0) meta |= KeyEvent.META_NUM_LOCK_ON;
        if (OpenWsaProto.getVarint(mf, 6, 0) != 0) meta |= KeyEvent.META_SCROLL_LOCK_ON;
        if (OpenWsaProto.getVarint(mf, 7, 0) != 0) meta |= KeyEvent.META_META_ON | KeyEvent.META_META_LEFT_ON;
        return meta;
    }

    private static int mapMouseButton(int btn) {
        if (btn == 1) return MotionEvent.BUTTON_PRIMARY;
        if (btn == 2) return MotionEvent.BUTTON_SECONDARY;
        if (btn == 3) return MotionEvent.BUTTON_TERTIARY;
        return 0;
    }

    private void handleMouse(byte[] sub) {
        List<OpenWsaProto.Field> f = OpenWsaProto.parse(sub);
        long wsaDispId = OpenWsaProto.getVarint(f, 1, 0);
        int action = (int) OpenWsaProto.getVarint(f, 3, 3);
        float x = getFloat(f, 4, 0f);
        float y = getFloat(f, 5, 0f);
        int button = (int) OpenWsaProto.getVarint(f, 6, 0);
        byte[] btnStateB = OpenWsaProto.getBytes(f, 7);
        byte[] modB = OpenWsaProto.getBytes(f, 8);
        float vScroll = getFloat(f, 9, 0f);
        float hScroll = getFloat(f, 10, 0f);

        int btnMask = 0;
        if (btnStateB != null) {
            List<OpenWsaProto.Field> bf = OpenWsaProto.parse(btnStateB);
            if (OpenWsaProto.getVarint(bf, 1, 0) != 0) btnMask |= MotionEvent.BUTTON_PRIMARY;
            if (OpenWsaProto.getVarint(bf, 2, 0) != 0) btnMask |= MotionEvent.BUTTON_SECONDARY;
            if (OpenWsaProto.getVarint(bf, 3, 0) != 0) btnMask |= MotionEvent.BUTTON_TERTIARY;
        }
        int meta = parseMetaState(modB);
        int androidDispId = resolveAndroidDisplayId(wsaDispId);
        long now = SystemClock.uptimeMillis();

        MotionEvent.PointerProperties[] props = new MotionEvent.PointerProperties[1];
        props[0] = new MotionEvent.PointerProperties();
        props[0].id = 0;
        props[0].toolType = MotionEvent.TOOL_TYPE_MOUSE;

        MotionEvent.PointerCoords[] coords = new MotionEvent.PointerCoords[1];
        coords[0] = new MotionEvent.PointerCoords();
        coords[0].x = x;
        coords[0].y = y;
        coords[0].pressure = (action == 0 || action == 2) ? 1.0f : 0.0f;
        coords[0].size = 1.0f;

        if (action == 4) { // Scroll
            coords[0].setAxisValue(MotionEvent.AXIS_VSCROLL, vScroll);
            coords[0].setAxisValue(MotionEvent.AXIS_HSCROLL, hScroll);
            MotionEvent ev = MotionEvent.obtain(
                    now, now, MotionEvent.ACTION_SCROLL,
                    1, props, coords, meta, btnMask, 1f, 1f,
                    0, 0, InputDevice.SOURCE_MOUSE, 0);
            inject(ev, androidDispId);
            ev.recycle();
        } else if (action == 3) { // Hover
            MotionEvent ev = MotionEvent.obtain(
                    now, now, MotionEvent.ACTION_HOVER_MOVE,
                    1, props, coords, meta, btnMask, 1f, 1f,
                    0, 0, InputDevice.SOURCE_MOUSE, 0);
            inject(ev, androidDispId);
            ev.recycle();
        } else if (action == 0) { // Down
            mMouseDownTime.put(androidDispId, now);
            int actBtn = mapMouseButton(button);
            MotionEvent evDown = MotionEvent.obtain(
                    now, now, MotionEvent.ACTION_DOWN,
                    1, props, coords, meta, btnMask | actBtn, 1f, 1f,
                    0, 0, InputDevice.SOURCE_MOUSE, 0);
            inject(evDown, androidDispId);
            evDown.recycle();

            if (actBtn != 0) {
                MotionEvent evPress = MotionEvent.obtain(
                        now, now, MotionEvent.ACTION_BUTTON_PRESS,
                        1, props, coords, meta, btnMask | actBtn, 1f, 1f,
                        0, 0, InputDevice.SOURCE_MOUSE, 0);
                setActionButtonSafe(evPress, actBtn);
                inject(evPress, androidDispId);
                evPress.recycle();
            }
        } else if (action == 2) { // Drag
            Long dt = mMouseDownTime.get(androidDispId);
            long downTime = (dt != null) ? dt : now;
            MotionEvent ev = MotionEvent.obtain(
                    downTime, now, MotionEvent.ACTION_MOVE,
                    1, props, coords, meta, btnMask, 1f, 1f,
                    0, 0, InputDevice.SOURCE_MOUSE, 0);
            inject(ev, androidDispId);
            ev.recycle();
        } else if (action == 1) { // Up
            Long dt = mMouseDownTime.remove(androidDispId);
            long downTime = (dt != null) ? dt : now;
            int actBtn = mapMouseButton(button);
            if (actBtn != 0) {
                MotionEvent evRel = MotionEvent.obtain(
                        downTime, now, MotionEvent.ACTION_BUTTON_RELEASE,
                        1, props, coords, meta, btnMask, 1f, 1f,
                        0, 0, InputDevice.SOURCE_MOUSE, 0);
                setActionButtonSafe(evRel, actBtn);
                inject(evRel, androidDispId);
                evRel.recycle();
            }
            MotionEvent evUp = MotionEvent.obtain(
                    downTime, now, MotionEvent.ACTION_UP,
                    1, props, coords, meta, btnMask, 1f, 1f,
                    0, 0, InputDevice.SOURCE_MOUSE, 0);
            inject(evUp, androidDispId);
            evUp.recycle();
        }
    }

    private void setActionButtonSafe(MotionEvent ev, int btn) {
        if (mSetActionButtonMethod == null) return;
        try {
            mSetActionButtonMethod.invoke(ev, btn);
        } catch (Throwable ignored) {}
    }

    private void handleTouch(byte[] sub) {
        List<OpenWsaProto.Field> f = OpenWsaProto.parse(sub);
        long wsaDispId = OpenWsaProto.getVarint(f, 1, 0);
        int touchAction = (int) OpenWsaProto.getVarint(f, 2, 0);
        int actIdx = (int) OpenWsaProto.getVarint(f, 4, 0);

        List<MotionEvent.PointerProperties> propList = new ArrayList<>();
        List<MotionEvent.PointerCoords> coordList = new ArrayList<>();
        boolean isStylus = false;

        for (OpenWsaProto.Field fld : f) {
            if (fld.fn == 3 && fld.wt == 2 && fld.bytes != null) {
                List<OpenWsaProto.Field> pf = OpenWsaProto.parse(fld.bytes);
                int pid = (int) OpenWsaProto.getVarint(pf, 1, propList.size());
                float px = OpenWsaProto.getFloat(pf, 2, 0f);
                float py = OpenWsaProto.getFloat(pf, 3, 0f);
                int tt = (int) OpenWsaProto.getVarint(pf, 4, 0);
                float pr = OpenWsaProto.getFloat(pf, 6, 1.0f);

                MotionEvent.PointerProperties pp = new MotionEvent.PointerProperties();
                pp.id = pid;
                if (tt == 1) {
                    pp.toolType = MotionEvent.TOOL_TYPE_STYLUS;
                    isStylus = true;
                } else if (tt == 2) {
                    pp.toolType = MotionEvent.TOOL_TYPE_ERASER;
                    isStylus = true;
                } else {
                    pp.toolType = MotionEvent.TOOL_TYPE_FINGER;
                }
                propList.add(pp);

                MotionEvent.PointerCoords pc = new MotionEvent.PointerCoords();
                pc.x = px;
                pc.y = py;
                pc.pressure = (touchAction == 1 || touchAction == 3 || touchAction == 5) ? 0f : (pr > 0f ? pr : 1.0f);
                pc.size = 1.0f;
                coordList.add(pc);
            }
        }
        if (propList.isEmpty()) return;

        int count = propList.size();
        if (actIdx < 0 || actIdx >= count) actIdx = 0;

        int androidDispId = resolveAndroidDisplayId(wsaDispId);
        long now = SystemClock.uptimeMillis();
        long downTime;
        int androidAction;
        if (touchAction == 0) { // InitialDown
            downTime = now;
            mTouchDownTime.put(androidDispId, downTime);
            androidAction = MotionEvent.ACTION_DOWN;
        } else {
            Long dt = mTouchDownTime.get(androidDispId);
            downTime = (dt != null) ? dt : now;
            if (touchAction == 1) {
                androidAction = MotionEvent.ACTION_UP;
                mTouchDownTime.remove(androidDispId);
            } else if (touchAction == 2) {
                androidAction = MotionEvent.ACTION_POINTER_DOWN | (actIdx << MotionEvent.ACTION_POINTER_INDEX_SHIFT);
            } else if (touchAction == 3) {
                androidAction = MotionEvent.ACTION_POINTER_UP | (actIdx << MotionEvent.ACTION_POINTER_INDEX_SHIFT);
            } else if (touchAction == 4) {
                androidAction = MotionEvent.ACTION_MOVE;
            } else {
                androidAction = MotionEvent.ACTION_CANCEL;
                mTouchDownTime.remove(androidDispId);
            }
        }

        int source = isStylus ? (InputDevice.SOURCE_STYLUS | InputDevice.SOURCE_TOUCHSCREEN)
                              : InputDevice.SOURCE_TOUCHSCREEN;
        MotionEvent ev = MotionEvent.obtain(
                downTime, now, androidAction, count,
                propList.toArray(new MotionEvent.PointerProperties[0]),
                coordList.toArray(new MotionEvent.PointerCoords[0]),
                0, 0, 1f, 1f, 0, 0, source, 0);
        inject(ev, androidDispId);
        ev.recycle();
    }

    private void handleKeyboard(byte[] sub) {
        List<OpenWsaProto.Field> f = OpenWsaProto.parse(sub);
        int vk = (int) OpenWsaProto.getVarint(f, 1, 0);
        boolean down = OpenWsaProto.getVarint(f, 2, 0) != 0;
        int meta = parseMetaState(OpenWsaProto.getBytes(f, 3));
        int keyCode = mapVkToAndroidKeyCode(vk);
        if (keyCode == KeyEvent.KEYCODE_UNKNOWN) return;
        long now = SystemClock.uptimeMillis();
        KeyEvent kev = new KeyEvent(now, now, down ? KeyEvent.ACTION_DOWN : KeyEvent.ACTION_UP,
                keyCode, 0, meta, 0, 0, 0, InputDevice.SOURCE_KEYBOARD);
        int display = mHostRelay
                ? mTaskDisplay.applyAsInt((int) OpenWsaProto.getVarint(f, 6, -1))
                : Display.DEFAULT_DISPLAY;
        inject(kev, display);
    }

    private static float getFloat(List<OpenWsaProto.Field> fields, int fn, float defVal) {
        return OpenWsaProto.getFloat(fields, fn, defVal);
    }

    private static int mapVkToAndroidKeyCode(int vk) {
        if (vk >= 'A' && vk <= 'Z') return KeyEvent.KEYCODE_A + (vk - 'A');
        if (vk >= '0' && vk <= '9') return KeyEvent.KEYCODE_0 + (vk - '0');
        switch (vk) {
            case 0x08: return KeyEvent.KEYCODE_DEL;
            case 0x09: return KeyEvent.KEYCODE_TAB;
            case 0x0D: return KeyEvent.KEYCODE_ENTER;
            case 0x1B: return KeyEvent.KEYCODE_ESCAPE;
            case 0x20: return KeyEvent.KEYCODE_SPACE;
            case 0x25: return KeyEvent.KEYCODE_DPAD_LEFT;
            case 0x26: return KeyEvent.KEYCODE_DPAD_UP;
            case 0x27: return KeyEvent.KEYCODE_DPAD_RIGHT;
            case 0x28: return KeyEvent.KEYCODE_DPAD_DOWN;
            case 0x2E: return KeyEvent.KEYCODE_FORWARD_DEL;
            case 0xA6: return KeyEvent.KEYCODE_BACK;
            default: return KeyEvent.KEYCODE_UNKNOWN;
        }
    }
}
