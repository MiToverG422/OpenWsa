package com.android.systemui.openwsa;

import android.accessibilityservice.AccessibilityServiceInfo;
import android.app.ActivityManager;
import android.app.AppOpsManager;
import android.content.ComponentCallbacks2;
import android.content.Context;
import android.content.Intent;
import android.database.ContentObserver;
import android.graphics.Bitmap;
import android.hardware.biometrics.IBiometricSysuiReceiver;
import android.hardware.biometrics.PromptInfo;
import android.media.MediaMetadata;
import android.media.session.MediaController;
import android.media.session.MediaSession;
import android.media.session.MediaSessionManager;
import android.media.session.PlaybackState;
import android.net.Uri;
import android.os.Debug;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.os.UserHandle;
import android.provider.Settings;
import android.util.Base64;
import android.util.Slog;
import android.view.accessibility.AccessibilityManager;

import com.android.systemui.keyguard.KeyguardService;

import java.io.BufferedReader;
import java.io.ByteArrayOutputStream;
import java.io.InputStreamReader;
import java.io.OutputStreamWriter;
import java.io.PrintWriter;
import java.net.InetAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * Event-driven host<->SystemUI control bridge running inside com.android.systemui on TCP 58532.
 * Zero services.jar patches required! Connects directly to OpenWsaSettings on Windows.
 */
public final class OpenWsaSysUiBridge implements OpenWsaVolumeController.Listener, OpenWsaStatusBar.AuthPromptListener {
    private static final String TAG = "OpenWsaSysUiBridge";
    public static final int TCP_PORT = 58532;

    private final Context mContext;
    private final OpenWsaThemeController mTheme;
    private final OpenWsaVolumeController mVolume;
    private final Handler mMainHandler = new Handler(Looper.getMainLooper());
    private final CopyOnWriteArrayList<Client> mClients = new CopyOnWriteArrayList<>();
    private final ExecutorService mBroadcastExec = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "OpenWsaSysUiBroadcast");
        t.setDaemon(true);
        return t;
    });

    private final ConcurrentHashMap<String, Set<String>> mActiveOps = new ConcurrentHashMap<>();
    private final ConcurrentHashMap<Long, IBiometricSysuiReceiver> mPendingAuth = new ConcurrentHashMap<>();
    private final Set<String> mLockedPackages = ConcurrentHashMap.newKeySet();
    private ContentObserver mKeyguardTimeoutObserver;
    private ContentObserver mWifiObserver;
    private ContentObserver mAirplaneObserver;

    private MediaSessionManager mMediaSessionManager;
    private final java.util.Map<MediaController, MediaController.Callback> mTrackedControllers = new java.util.HashMap<>();
    private volatile String mLastMediaJson = "{}";
    private volatile String mLastActiveMediaPkg = "";
    private volatile String mLastMediaDedupKey = "";
    private volatile String mLastArtHash = "";
    private volatile String mLastArtB64 = "";
    private volatile long mLastMediaBroadcastMs = 0L;
    private volatile long mLastHostAirplaneSetMs = 0L;
    private volatile int mLastObservedAirplane = -1;
    private volatile long mLastHostWifiSetMs = 0L;
    private volatile int mLastObservedWifi = -1;
    private volatile boolean mHostLocationActive = false;
    private volatile double mLastHostLat = 0.0;
    private volatile double mLastHostLon = 0.0;
    private volatile long mLastHostLocTimeMs = 0L;
    private volatile int mHostLocInjectCount = 0;

    public OpenWsaSysUiBridge(Context context, OpenWsaThemeController theme, OpenWsaVolumeController volume) {
        mContext = context;
        mTheme = theme;
        mVolume = volume;
    }

    public void start() {
        // Only the AF_VSOCK channels carry host commands on Android 17.
        initMediaWatcher();
        initPrivacyWatcher();
        initAirplaneWatcher();
        initWifiWatcher();
        initKeyguardAndTimeoutWatcher();
    }

    private static final String SETTING_LOCK_AFTER_TIMEOUT = "lock_screen_lock_after_timeout";
    private static final long DEFAULT_SCREEN_OFF_TIMEOUT_MS = 30000L;
    private static final long DEFAULT_LOCK_AFTER_TIMEOUT_MS = 5000L;

    private long getScreenOffTimeoutMs() {
        try {
            long t = Settings.System.getLong(
                    mContext.getContentResolver(), Settings.System.SCREEN_OFF_TIMEOUT, DEFAULT_SCREEN_OFF_TIMEOUT_MS);
            if (t < 5000L || t >= 86400000L) {
                return DEFAULT_SCREEN_OFF_TIMEOUT_MS;
            }
            return t;
        } catch (Throwable ignored) {
            return DEFAULT_SCREEN_OFF_TIMEOUT_MS;
        }
    }

    private long getLockAfterTimeoutMs() {
        try {
            long t = Settings.Secure.getLong(
                    mContext.getContentResolver(), SETTING_LOCK_AFTER_TIMEOUT, DEFAULT_LOCK_AFTER_TIMEOUT_MS);
            if (t < 0L || t >= 86400000L) {
                return DEFAULT_LOCK_AFTER_TIMEOUT_MS;
            }
            return t;
        } catch (Throwable ignored) {
            return DEFAULT_LOCK_AFTER_TIMEOUT_MS;
        }
    }

    private String buildKeyguardLine() {
        boolean secure = KeyguardService.isDeviceSecure(mContext);
        boolean locked = secure && KeyguardService.isCurrentlyLocked();
        long timeoutMs = getScreenOffTimeoutMs() + getLockAfterTimeoutMs();
        return "KEYGUARD " + (secure ? 1 : 0) + " " + (locked ? 1 : 0) + " " + timeoutMs;
    }

    private void initKeyguardAndTimeoutWatcher() {
        KeyguardService.addStateListener((secure, locked) -> broadcastLine(buildKeyguardLine()));
        try {
            // Ensure default 5s auto-lock delay is initialized when unset so Settings UI stays in sync
            String curLockAfter = Settings.Secure.getString(
                    mContext.getContentResolver(), SETTING_LOCK_AFTER_TIMEOUT);
            if (curLockAfter == null || curLockAfter.isEmpty()) {
                Settings.Secure.putLong(
                        mContext.getContentResolver(), SETTING_LOCK_AFTER_TIMEOUT, DEFAULT_LOCK_AFTER_TIMEOUT_MS);
            }
        } catch (Throwable ignored) {
        }
        try {
            mKeyguardTimeoutObserver = new ContentObserver(mMainHandler) {
                @Override
                public void onChange(boolean selfChange) {
                    String line = buildKeyguardLine();
                    Slog.i(TAG, "Timeout setting changed -> " + line);
                    broadcastLine(line);
                }

                @Override
                public void onChange(boolean selfChange, Uri uri) {
                    onChange(selfChange);
                }
            };
            Uri screenOffUri = Settings.System.getUriFor(Settings.System.SCREEN_OFF_TIMEOUT);
            Uri lockAfterUri = Settings.Secure.getUriFor(SETTING_LOCK_AFTER_TIMEOUT);
            mContext.getContentResolver().registerContentObserver(screenOffUri, true, mKeyguardTimeoutObserver);
            mContext.getContentResolver().registerContentObserver(lockAfterUri, true, mKeyguardTimeoutObserver);
            Slog.i(TAG, "Keyguard & timeout watcher started (screenOff=" + getScreenOffTimeoutMs()
                    + "ms lockAfter=" + getLockAfterTimeoutMs() + "ms -> " + buildKeyguardLine() + ")");
        } catch (Throwable t) {
            Slog.w(TAG, "Keyguard timeout ContentObserver unavailable", t);
        }
    }

    private void initWifiWatcher() {
        try {
            mLastObservedWifi = Settings.Global.getInt(
                    mContext.getContentResolver(), Settings.Global.WIFI_ON, 0) != 0 ? 1 : 0;
            Uri uri = Settings.Global.getUriFor(Settings.Global.WIFI_ON);
            ContentObserver observer = new ContentObserver(mMainHandler) {
                @Override
                public void onChange(boolean selfChange) {
                    int cur = 0;
                    try {
                        cur = Settings.Global.getInt(
                                mContext.getContentResolver(), Settings.Global.WIFI_ON, 0) != 0 ? 1 : 0;
                    } catch (Throwable ignored) {
                    }
                    boolean changed = (cur != mLastObservedWifi);
                    mLastObservedWifi = cur;
                    broadcastLine("STATUS " + buildStatusJson());
                    long elapsed = SystemClock.elapsedRealtime() - mLastHostWifiSetMs;
                    if (changed && elapsed > 1200L) {
                        Slog.i(TAG, "Android-initiated Wi-Fi toggle -> " + (cur != 0));
                        broadcastLine("WIFI_CHANGED " + cur);
                    }
                }
            };
            mContext.getContentResolver().registerContentObserver(uri, false, observer);
            Slog.i(TAG, "Wi-Fi ContentObserver started (initial=" + mLastObservedWifi + ")");
        } catch (Throwable t) {
            Slog.w(TAG, "Wi-Fi ContentObserver unavailable", t);
        }
    }

    private void initAirplaneWatcher() {
        try {
            mLastObservedAirplane = Settings.Global.getInt(
                    mContext.getContentResolver(), Settings.Global.AIRPLANE_MODE_ON, 0);
            Uri uri = Settings.Global.getUriFor(Settings.Global.AIRPLANE_MODE_ON);
            ContentObserver observer = new ContentObserver(mMainHandler) {
                @Override
                public void onChange(boolean selfChange) {
                    int cur = 0;
                    try {
                        cur = Settings.Global.getInt(
                                mContext.getContentResolver(), Settings.Global.AIRPLANE_MODE_ON, 0);
                    } catch (Throwable ignored) {
                    }
                    boolean changed = (cur != mLastObservedAirplane);
                    mLastObservedAirplane = cur;
                    broadcastLine("STATUS " + buildStatusJson());
                    long elapsed = SystemClock.elapsedRealtime() - mLastHostAirplaneSetMs;
                    if (changed && elapsed > 900L) {
                        Slog.i(TAG, "Android-initiated Airplane Mode change -> " + (cur != 0));
                        broadcastLine("AIRPLANE_CHANGED " + (cur != 0 ? 1 : 0));
                    }
                }
            };
            mContext.getContentResolver().registerContentObserver(uri, false, observer);
            Slog.i(TAG, "Airplane Mode ContentObserver started (initial=" + mLastObservedAirplane + ")");
        } catch (Throwable t) {
            Slog.w(TAG, "Airplane Mode ContentObserver unavailable", t);
        }
    }

    private void initMediaWatcher() {
        try {
            mMediaSessionManager = (MediaSessionManager) mContext.getSystemService(Context.MEDIA_SESSION_SERVICE);
            if (mMediaSessionManager != null) {
                mMediaSessionManager.addOnActiveSessionsChangedListener(
                        controllers -> syncMediaControllersAndRefresh(controllers),
                        null,
                        mMainHandler);
                syncMediaControllersAndRefresh(mMediaSessionManager.getActiveSessions(null));
                Slog.i(TAG, "MediaSession watcher started (with live PlaybackState/Metadata callbacks)");
            }
        } catch (Throwable t) {
            Slog.w(TAG, "MediaSession watcher unavailable", t);
        }
    }

    private void syncMediaControllersAndRefresh(List<MediaController> controllers) {
        synchronized (mTrackedControllers) {
            for (Map.Entry<MediaController, MediaController.Callback> e : mTrackedControllers.entrySet()) {
                try {
                    e.getKey().unregisterCallback(e.getValue());
                } catch (Throwable ignored) {
                }
            }
            mTrackedControllers.clear();
            if (controllers != null) {
                for (MediaController mc : controllers) {
                    if (mc == null) continue;
                    MediaController.Callback cb = new MediaController.Callback() {
                        @Override
                        public void onPlaybackStateChanged(PlaybackState state) {
                            try {
                                if (mMediaSessionManager != null) {
                                    refreshMediaState(mMediaSessionManager.getActiveSessions(null));
                                }
                            } catch (Throwable ignored) {
                            }
                        }

                        @Override
                        public void onMetadataChanged(MediaMetadata metadata) {
                            try {
                                if (mMediaSessionManager != null) {
                                    refreshMediaState(mMediaSessionManager.getActiveSessions(null));
                                }
                            } catch (Throwable ignored) {
                            }
                        }

                        @Override
                        public void onSessionDestroyed() {
                            try {
                                if (mMediaSessionManager != null) {
                                    syncMediaControllersAndRefresh(mMediaSessionManager.getActiveSessions(null));
                                }
                            } catch (Throwable ignored) {
                            }
                        }
                    };
                    try {
                        mc.registerCallback(cb, mMainHandler);
                        mTrackedControllers.put(mc, cb);
                    } catch (Throwable ignored) {
                    }
                }
            }
        }
        refreshMediaState(controllers);
    }

    private void initPrivacyWatcher() {
        try {
            AppOpsManager appOps = (AppOpsManager) mContext.getSystemService(Context.APP_OPS_SERVICE);
            if (appOps != null) {
                String[] ops = new String[] {
                        AppOpsManager.OPSTR_RECORD_AUDIO,
                        AppOpsManager.OPSTR_CAMERA,
                        AppOpsManager.OPSTR_FINE_LOCATION,
                        AppOpsManager.OPSTR_COARSE_LOCATION
                };
                appOps.startWatchingActive(ops, mBroadcastExec, new AppOpsManager.OnOpActiveChangedListener() {
                    @Override
                    public void onOpActiveChanged(String op, int uid, String packageName, boolean active) {
                        handleOpActive(op, uid, packageName, active);
                    }

                    @Override
                    public void onOpActiveChanged(String op, int uid, String packageName, String attributionTag,
                                                  boolean active, int attributionFlags, int attributionChainId) {
                        handleOpActive(op, uid, packageName, active);
                    }

                    @Override
                    public void onOpActiveChanged(String op, int uid, String packageName, String attributionTag,
                                                  int virtualDeviceId, boolean active, int attributionFlags, int attributionChainId) {
                        handleOpActive(op, uid, packageName, active);
                    }
                });
                Slog.i(TAG, "AppOps privacy watcher started");
            }
        } catch (Throwable t) {
            Slog.w(TAG, "AppOps privacy watcher unavailable", t);
        }
    }

    private void handleOpActive(String op, int uid, String packageName, boolean active) {
        if (op == null) return;
        Set<String> set = mActiveOps.computeIfAbsent(op, k -> ConcurrentHashMap.newKeySet());
        String key = (packageName != null && !packageName.isEmpty()) ? packageName : ("uid:" + uid);
        if (active) {
            set.add(key);
        } else {
            set.remove(key);
        }
        broadcastLine("PRIVACY " + buildPrivacyJson());
    }

    private static String esc(String s) {
        if (s == null) return "";
        StringBuilder sb = new StringBuilder(s.length() + 8);
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            switch (c) {
                case '"': sb.append("\\\""); break;
                case '\\': sb.append("\\\\"); break;
                case '\n': sb.append("\\n"); break;
                case '\r': sb.append("\\r"); break;
                case '\t': sb.append("\\t"); break;
                default:
                    if (c < 0x20) {
                        sb.append(String.format("\\u%04x", (int) c));
                    } else {
                        sb.append(c);
                    }
            }
        }
        return sb.toString();
    }

    private MediaController pickActiveMediaController(List<MediaController> controllers) {
        if (controllers == null || controllers.isEmpty()) {
            return null;
        }
        // 1. Prefer an actively playing or buffering controller
        for (MediaController mc : controllers) {
            if (mc == null) continue;
            PlaybackState ps = mc.getPlaybackState();
            if (ps != null && (ps.getState() == PlaybackState.STATE_PLAYING
                    || ps.getState() == PlaybackState.STATE_BUFFERING)) {
                return mc;
            }
        }
        // 2. Next prefer the last active package so paused Resume/Next hits the right app
        String lastPkg = mLastActiveMediaPkg;
        if (lastPkg != null && !lastPkg.isEmpty()) {
            for (MediaController mc : controllers) {
                if (mc != null && lastPkg.equals(mc.getPackageName())) {
                    return mc;
                }
            }
        }
        // 3. Fallback to first controller
        return controllers.get(0);
    }

    private String[] extractMediaArt(MediaMetadata meta) {
        if (meta == null) {
            return new String[] { "", "" };
        }
        try {
            Bitmap bmp = meta.getBitmap(MediaMetadata.METADATA_KEY_ALBUM_ART);
            if (bmp == null) bmp = meta.getBitmap(MediaMetadata.METADATA_KEY_ART);
            if (bmp == null) bmp = meta.getBitmap(MediaMetadata.METADATA_KEY_DISPLAY_ICON);
            if (bmp == null || bmp.isRecycled()) {
                return new String[] { "", "" };
            }
            int w = bmp.getWidth();
            int h = bmp.getHeight();
            if (w <= 0 || h <= 0) {
                return new String[] { "", "" };
            }
            Bitmap scaled = bmp;
            boolean needRecycleScaled = false;
            int maxDim = 256;
            if (w > maxDim || h > maxDim) {
                float scale = (float) maxDim / Math.max(w, h);
                int nw = Math.max(1, Math.round(w * scale));
                int nh = Math.max(1, Math.round(h * scale));
                scaled = Bitmap.createScaledBitmap(bmp, nw, nh, true);
                needRecycleScaled = (scaled != bmp);
            }
            ByteArrayOutputStream baos = new ByteArrayOutputStream(8192);
            scaled.compress(Bitmap.CompressFormat.JPEG, 82, baos);
            if (needRecycleScaled) {
                scaled.recycle();
            }
            byte[] jpeg = baos.toByteArray();
            if (jpeg.length == 0 || jpeg.length > 256 * 1024) {
                return new String[] { "", "" };
            }
            String hash = Integer.toHexString(Arrays.hashCode(jpeg)) + "_" + jpeg.length;
            String b64 = Base64.encodeToString(jpeg, Base64.NO_WRAP);
            return new String[] { hash, b64 };
        } catch (Throwable ignored) {
            return new String[] { "", "" };
        }
    }

    private void refreshMediaState(List<MediaController> controllers) {
        try {
            if (controllers == null || controllers.isEmpty()) {
                mLastMediaJson = "{}";
                mLastActiveMediaPkg = "";
                mLastMediaDedupKey = "";
                mLastArtHash = "";
                mLastArtB64 = "";
                broadcastLine("MEDIA {}");
                return;
            }
            MediaController active = pickActiveMediaController(controllers);
            if (active == null) {
                return;
            }
            String pkg = active.getPackageName();
            if (pkg == null) pkg = "";
            mLastActiveMediaPkg = pkg;

            PlaybackState ps = active.getPlaybackState();
            int st = (ps != null) ? ps.getState() : PlaybackState.STATE_NONE;
            boolean playing = (st == PlaybackState.STATE_PLAYING);
            long actions = (ps != null) ? ps.getActions() : 0L;
            boolean canNext = (actions & PlaybackState.ACTION_SKIP_TO_NEXT) != 0L;
            boolean canPrev = (actions & PlaybackState.ACTION_SKIP_TO_PREVIOUS) != 0L;
            boolean canPlay = (actions & (PlaybackState.ACTION_PLAY | PlaybackState.ACTION_PLAY_PAUSE)) != 0L || !playing;
            boolean canPause = (actions & (PlaybackState.ACTION_PAUSE | PlaybackState.ACTION_PLAY_PAUSE)) != 0L || playing;
            boolean canStop = (actions & PlaybackState.ACTION_STOP) != 0L;
            long posMs = (ps != null && ps.getPosition() >= 0L) ? ps.getPosition() : 0L;

            String title = "";
            String artist = "";
            String album = "";
            long durMs = 0L;
            String artHash = "";
            String artB64 = "";
            MediaMetadata meta = active.getMetadata();
            if (meta != null) {
                String t = meta.getString(MediaMetadata.METADATA_KEY_TITLE);
                String a = meta.getString(MediaMetadata.METADATA_KEY_ARTIST);
                String al = meta.getString(MediaMetadata.METADATA_KEY_ALBUM);
                if (t != null) title = t;
                if (a != null) artist = a;
                if (al != null) album = al;
                durMs = Math.max(0L, meta.getLong(MediaMetadata.METADATA_KEY_DURATION));
                String[] art = extractMediaArt(meta);
                artHash = art[0];
                artB64 = art[1];
            }

            boolean artChanged = !artHash.equals(mLastArtHash);
            if (artChanged) {
                mLastArtHash = artHash;
                mLastArtB64 = artB64;
            }

            String dedupKey = pkg + "|" + playing + "|" + st + "|" + title + "|" + artist + "|" + album
                    + "|" + canNext + "|" + canPrev + "|" + canPlay + "|" + canPause + "|" + durMs + "|" + artHash;
            long nowMs = SystemClock.elapsedRealtime();
            boolean sameMetadata = dedupKey.equals(mLastMediaDedupKey);
            if (sameMetadata && (nowMs - mLastMediaBroadcastMs < 1500L)) {
                return; // Suppress rapid duplicate Chrome playback callbacks
            }
            mLastMediaDedupKey = dedupKey;
            mLastMediaBroadcastMs = nowMs;

            String baseFields = "{\"pkg\":\"" + esc(pkg)
                    + "\",\"playing\":" + playing
                    + ",\"state\":" + st
                    + ",\"canNext\":" + canNext
                    + ",\"canPrev\":" + canPrev
                    + ",\"canPlay\":" + canPlay
                    + ",\"canPause\":" + canPause
                    + ",\"canStop\":" + canStop
                    + ",\"posMs\":" + posMs
                    + ",\"durMs\":" + durMs
                    + ",\"title\":\"" + esc(title)
                    + "\",\"artist\":\"" + esc(artist)
                    + "\",\"album\":\"" + esc(album)
                    + "\",\"artHash\":\"" + esc(artHash) + "\"";

            // Always store full JSON (including artB64) in mLastMediaJson for newly connecting clients
            if (!mLastArtB64.isEmpty()) {
                mLastMediaJson = baseFields + ",\"artB64\":\"" + mLastArtB64 + "\"}";
            } else {
                mLastMediaJson = baseFields + "}";
            }

            // Live broadcast only carries artB64 when artwork actually changed
            String liveJson = (artChanged && !mLastArtB64.isEmpty())
                    ? (baseFields + ",\"artB64\":\"" + mLastArtB64 + "\"}")
                    : (baseFields + "}");
            broadcastLine("MEDIA " + liveJson);
        } catch (Throwable ignored) {
        }
    }

    private String buildPrivacyJson() {
        StringBuilder sb = new StringBuilder("{");
        boolean firstEntry = true;
        for (Map.Entry<String, Set<String>> e : mActiveOps.entrySet()) {
            Set<String> pkgs = e.getValue();
            if (pkgs == null || pkgs.isEmpty()) continue;
            if (!firstEntry) sb.append(',');
            firstEntry = false;
            sb.append('"').append(esc(e.getKey())).append("\":[");
            boolean firstPkg = true;
            for (String pkg : pkgs) {
                if (!firstPkg) sb.append(',');
                firstPkg = false;
                sb.append('"').append(esc(pkg)).append('"');
            }
            sb.append(']');
        }
        sb.append('}');
        return sb.toString();
    }

    private String buildStatusJson() {
        boolean airplane = false;
        boolean wifi = false;
        boolean screenReader = false;
        try {
            airplane = Settings.Global.getInt(mContext.getContentResolver(), Settings.Global.AIRPLANE_MODE_ON, 0) != 0;
        } catch (Throwable ignored) {
        }
        try {
            wifi = Settings.Global.getInt(mContext.getContentResolver(), Settings.Global.WIFI_ON, 0) != 0;
        } catch (Throwable ignored) {
        }
        try {
            screenReader = Settings.Secure.getInt(mContext.getContentResolver(), "openwsa_screen_reader_enabled", 0) != 0
                    || Settings.Secure.getInt(mContext.getContentResolver(), Settings.Secure.TOUCH_EXPLORATION_ENABLED, 0) != 0;
        } catch (Throwable ignored) {
        }
        return "{\"accent\":\"" + esc(mTheme.getCurrentAccentHex())
                + "\",\"dark\":" + mTheme.isDarkMode()
                + ",\"airplane\":" + airplane
                + ",\"wifi\":" + wifi
                + ",\"screenReader\":" + screenReader
                + ",\"vol\":" + mVolume.getMusicVolumePercent()
                + ",\"muted\":" + mVolume.isMusicMuted()
                + ",\"pssKb\":" + Debug.getPss() + "}";
    }

    private String setScreenReader(boolean enabled) {
        try {
            android.content.ContentResolver cr = mContext.getContentResolver();
            java.util.LinkedHashSet<String> activeServices = new java.util.LinkedHashSet<>();
            String current = Settings.Secure.getString(cr, Settings.Secure.ENABLED_ACCESSIBILITY_SERVICES);
            if (current != null && !current.isEmpty()) {
                for (String s : current.split(":")) {
                    String trimmed = s.trim();
                    if (!trimmed.isEmpty()) {
                        activeServices.add(trimmed);
                    }
                }
            }

            java.util.List<String> spokenServices = new java.util.ArrayList<>();
            try {
                AccessibilityManager am = (AccessibilityManager) mContext.getSystemService(Context.ACCESSIBILITY_SERVICE);
                if (am != null) {
                    List<AccessibilityServiceInfo> installed = am.getInstalledAccessibilityServiceList();
                    if (installed != null) {
                        for (AccessibilityServiceInfo info : installed) {
                            if (info == null) continue;
                            String id = info.getId();
                            if (id == null || id.isEmpty()) continue;
                            if (id.contains("InputAccessibilityService")) continue; // Preserve WSA keyboard bridge
                            boolean spoken = (info.feedbackType & AccessibilityServiceInfo.FEEDBACK_SPOKEN) != 0
                                    || id.toLowerCase().contains("talkback")
                                    || id.toLowerCase().contains("screenreader");
                            if (spoken) {
                                spokenServices.add(id);
                            }
                        }
                    }
                }
            } catch (Throwable ignored) {
            }

            if (enabled) {
                activeServices.addAll(spokenServices);
            } else {
                activeServices.removeAll(spokenServices);
            }

            StringBuilder joined = new StringBuilder();
            for (String s : activeServices) {
                if (joined.length() > 0) joined.append(':');
                joined.append(s);
            }
            Settings.Secure.putString(cr, Settings.Secure.ENABLED_ACCESSIBILITY_SERVICES, joined.toString());
            Settings.Secure.putInt(cr, Settings.Secure.ACCESSIBILITY_ENABLED,
                    (enabled || !activeServices.isEmpty()) ? 1 : 0);
            Settings.Secure.putInt(cr, Settings.Secure.TOUCH_EXPLORATION_ENABLED, enabled ? 1 : 0);
            Settings.Secure.putInt(cr, "openwsa_screen_reader_enabled", enabled ? 1 : 0);

            Slog.i(TAG, "Synced Windows Screen Reader -> " + enabled + " (spokenServices=" + spokenServices.size() + ")");
            broadcastLine("STATUS " + buildStatusJson());
            return "OK SCREEN_READER=" + (enabled ? 1 : 0);
        } catch (Throwable t) {
            Slog.w(TAG, "setScreenReader failed", t);
            return "ERR SCREEN_READER " + t.getClass().getSimpleName();
        }
    }

    private String setWifiEnabledFromHost(boolean enabled) {
        try {
            mLastHostWifiSetMs = SystemClock.elapsedRealtime();
            int target = enabled ? 1 : 0;
            mLastObservedWifi = target;
            boolean ok = false;
            try {
                Object wm = mContext.getSystemService(Context.WIFI_SERVICE);
                if (wm != null) {
                    Object res = wm.getClass().getMethod("setWifiEnabled", boolean.class).invoke(wm, enabled);
                    ok = Boolean.TRUE.equals(res);
                }
            } catch (Throwable ignored) {
            }
            if (!ok) {
                Settings.Global.putInt(mContext.getContentResolver(), Settings.Global.WIFI_ON, target);
            }
            Slog.i(TAG, "Synced Wi-Fi from host -> " + enabled + " (wm=" + ok + ")");
            broadcastLine("STATUS " + buildStatusJson());
            return "OK WIFI=" + target;
        } catch (Throwable t) {
            Slog.w(TAG, "setWifiEnabledFromHost failed", t);
            return "ERR WIFI " + t.getClass().getSimpleName();
        }
    }

    private String setAirplaneMode(boolean enabled) {
        try {
            mLastHostAirplaneSetMs = SystemClock.elapsedRealtime();
            int target = enabled ? 1 : 0;
            mLastObservedAirplane = target;
            boolean usedCm = false;
            try {
                Object cm = mContext.getSystemService(Context.CONNECTIVITY_SERVICE);
                if (cm != null) {
                    cm.getClass().getMethod("setAirplaneMode", boolean.class).invoke(cm, enabled);
                    usedCm = true;
                }
            } catch (Throwable ignored) {
            }
            if (!usedCm) {
                Settings.Global.putInt(mContext.getContentResolver(), Settings.Global.AIRPLANE_MODE_ON, target);
                Intent intent = new Intent(Intent.ACTION_AIRPLANE_MODE_CHANGED);
                intent.putExtra("state", enabled);
                mContext.sendBroadcastAsUser(intent, UserHandle.ALL);
            }
            Slog.i(TAG, "Synced Airplane Mode from host -> " + enabled + " (cm=" + usedCm + ")");
            broadcastLine("STATUS " + buildStatusJson());
            return "OK AIRPLANE=" + target;
        } catch (Throwable t) {
            Slog.w(TAG, "setAirplaneMode failed", t);
            return "ERR AIRPLANE " + t.getClass().getSimpleName();
        }
    }

    private String runMediaSelfTest() {
        try {
            mMainHandler.post(() -> {
                try {
                    MediaSession ms = new MediaSession(mContext, "OpenWsaSmtcProbe");
                    ms.setFlags(MediaSession.FLAG_HANDLES_MEDIA_BUTTONS | MediaSession.FLAG_HANDLES_TRANSPORT_CONTROLS);
                    ms.setMetadata(new MediaMetadata.Builder()
                            .putString(MediaMetadata.METADATA_KEY_TITLE, "OpenWsa SMTC Live Test")
                            .putString(MediaMetadata.METADATA_KEY_ARTIST, "Android 15 SystemUI")
                            .putString(MediaMetadata.METADATA_KEY_ALBUM, "OpenWsa Bridge")
                            .build());
                    ms.setPlaybackState(new PlaybackState.Builder()
                            .setActions(PlaybackState.ACTION_PLAY | PlaybackState.ACTION_PAUSE | PlaybackState.ACTION_PLAY_PAUSE)
                            .setState(PlaybackState.STATE_PLAYING, 0, 1.0f)
                            .build());
                    ms.setActive(true);
                    Slog.i(TAG, "MEDIA_SELFTEST: activated real Android MediaSession for 6s");
                    mMainHandler.postDelayed(() -> {
                        try {
                            ms.setActive(false);
                            ms.release();
                            Slog.i(TAG, "MEDIA_SELFTEST: released test MediaSession");
                        } catch (Throwable ignored) {
                        }
                    }, 6000L);
                } catch (Throwable t) {
                    Slog.w(TAG, "MEDIA_SELFTEST failed", t);
                }
            });
            return "OK MEDIA_SELFTEST";
        } catch (Throwable t) {
            return "ERR MEDIA_SELFTEST " + t.getClass().getSimpleName();
        }
    }

    private String dispatchMediaCommand(String action) {
        try {
            if (mMediaSessionManager == null) {
                return "ERR NO_MEDIA_MGR";
            }
            List<MediaController> controllers = mMediaSessionManager.getActiveSessions(null);
            if (controllers == null || controllers.isEmpty()) {
                return "ERR NO_SESSION";
            }
            MediaController mc = pickActiveMediaController(controllers);
            if (mc == null) {
                return "ERR NO_SESSION";
            }
            MediaController.TransportControls tc = mc.getTransportControls();
            Slog.i(TAG, "MEDIA_CMD action=" + action + " -> pkg=" + mc.getPackageName());
            if ("play".equalsIgnoreCase(action)) {
                tc.play();
            } else if ("pause".equalsIgnoreCase(action)) {
                tc.pause();
            } else if ("toggle".equalsIgnoreCase(action)) {
                PlaybackState ps = mc.getPlaybackState();
                if (ps != null && ps.getState() == PlaybackState.STATE_PLAYING) {
                    tc.pause();
                } else {
                    tc.play();
                }
            } else if ("next".equalsIgnoreCase(action)) {
                tc.skipToNext();
            } else if ("prev".equalsIgnoreCase(action)) {
                tc.skipToPrevious();
            } else if ("stop".equalsIgnoreCase(action)) {
                tc.stop();
            } else {
                return "ERR UNKNOWN_MEDIA_CMD";
            }
            return "OK MEDIA_CMD " + action;
        } catch (Throwable t) {
            return "ERR MEDIA_CMD " + t.getClass().getSimpleName();
        }
    }

    @Override
    public void onAndroidVolumeChanged(int percent, boolean muted) {
        broadcastLine("VOL " + percent + " " + (muted ? 1 : 0));
    }

    @Override
    public void onShowAuthDialog(long requestId, PromptInfo promptInfo, IBiometricSysuiReceiver receiver, String opPackageName) {
        if (receiver != null) {
            mPendingAuth.put(requestId, receiver);
        }
        String title = "";
        String subtitle = "";
        if (promptInfo != null) {
            CharSequence t = promptInfo.getTitle();
            CharSequence s = promptInfo.getSubtitle();
            if (t != null) title = t.toString();
            if (s != null) subtitle = s.toString();
        }
        String json = "{\"reqId\":" + requestId
                + ",\"pkg\":\"" + esc(opPackageName)
                + "\",\"title\":\"" + esc(title)
                + "\",\"subtitle\":\"" + esc(subtitle) + "\"}";
        broadcastLine("AUTH_REQ " + json);
    }

    @Override
    public void onHideAuthDialog(long requestId) {
        mPendingAuth.remove(requestId);
        broadcastLine("AUTH_HIDE " + requestId);
    }

    private static boolean isValidPackageName(String pkg) {
        if (pkg == null || pkg.isEmpty() || pkg.length() > 128) {
            return false;
        }
        for (int i = 0; i < pkg.length(); i++) {
            char c = pkg.charAt(i);
            boolean ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                    || (c >= '0' && c <= '9') || c == '.' || c == '_';
            if (!ok) {
                return false;
            }
        }
        return true;
    }

    private static boolean isProtectedCorePackage(String pkg) {
        if (pkg == null || pkg.isEmpty()) return true;
        return "android".equals(pkg)
                || "system".equals(pkg)
                || "com.android.systemui".equals(pkg)
                || "com.android.phone".equals(pkg)
                || "com.google.android.gms".equals(pkg)
                || "com.google.android.gsf".equals(pkg)
                || "com.android.inputmethod.latin".equals(pkg)
                || "com.google.android.inputmethod.latin".equals(pkg)
                || "com.microsoft.windows.userapp".equals(pkg)
                || "com.microsoft.windows.systemapp".equals(pkg);
    }

    private String setAppBackgroundLock(String pkg, boolean locked) {
        if (!isValidPackageName(pkg)) {
            return "ERR LOCK_APP INVALID_PKG";
        }
        if (locked) {
            mLockedPackages.add(pkg);
        } else {
            mLockedPackages.remove(pkg);
        }

        boolean idleOk = false;
        try {
            Class<?> smCls = Class.forName("android.os.ServiceManager");
            Object binder = smCls.getMethod("getService", String.class).invoke(null, "deviceidle");
            if (binder != null) {
                Class<?> stubCls = Class.forName("android.os.IDeviceIdleController$Stub");
                Object idleSvc = stubCls.getMethod("asInterface", Class.forName("android.os.IBinder"))
                        .invoke(null, binder);
                if (idleSvc != null) {
                    if (locked) {
                        idleSvc.getClass().getMethod("addPowerSaveWhitelistApp", String.class).invoke(idleSvc, pkg);
                    } else {
                        idleSvc.getClass().getMethod("removePowerSaveWhitelistApp", String.class).invoke(idleSvc, pkg);
                    }
                    idleOk = true;
                }
            }
        } catch (Throwable t) {
            Slog.w(TAG, "LOCK_APP deviceidle call failed for " + pkg + ": " + t.getMessage());
        }

        boolean bucketOk = false;
        boolean opsOk = false;
        if (locked) {
            try {
                Object usm = mContext.getSystemService(Context.USAGE_STATS_SERVICE);
                if (usm != null) {
                    // UsageStatsManager.STANDBY_BUCKET_ACTIVE == 10
                    usm.getClass().getMethod("setAppStandbyBucket", String.class, int.class).invoke(usm, pkg, 10);
                    bucketOk = true;
                }
            } catch (Throwable t) {
                Slog.w(TAG, "LOCK_APP standby bucket call failed for " + pkg + ": " + t.getMessage());
            }

            try {
                int uid = mContext.getPackageManager().getPackageUid(pkg, 0);
                AppOpsManager aom = (AppOpsManager) mContext.getSystemService(Context.APP_OPS_SERVICE);
                if (aom != null && uid > 0) {
                    java.lang.reflect.Method setMode = aom.getClass().getMethod(
                            "setMode", String.class, int.class, String.class, int.class);
                    setMode.invoke(aom, "android:run_in_background", uid, pkg, AppOpsManager.MODE_ALLOWED);
                    setMode.invoke(aom, "android:run_any_in_background", uid, pkg, AppOpsManager.MODE_ALLOWED);
                    opsOk = true;
                }
            } catch (Throwable t) {
                Slog.w(TAG, "LOCK_APP appops call failed for " + pkg + ": " + t.getMessage());
            }
        }

        Slog.i(TAG, "LOCK_APP pkg=" + pkg + " locked=" + locked
                + " idle=" + idleOk + " bucket=" + bucketOk + " ops=" + opsOk
                + " totalLocked=" + mLockedPackages.size());
        return "OK LOCK_APP " + pkg + " " + (locked ? 1 : 0);
    }

    private String openDevSettings() {
        try {
            try {
                Settings.Global.putInt(
                        mContext.getContentResolver(),
                        Settings.Global.DEVELOPMENT_SETTINGS_ENABLED,
                        1);
            } catch (Throwable t) {
                Slog.w(TAG, "OPEN_DEV_SETTINGS enable global failed: " + t.getMessage());
            }
            try {
                Intent intent = new Intent();
                intent.setClassName(
                        "com.android.settings",
                        "com.android.settings.Settings$DevelopmentSettingsDashboardActivity");
                intent.putExtra(":settings:is_second_layer_page", true);
                intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TOP);
                mContext.startActivity(intent);
                Slog.i(TAG, "OPEN_DEV_SETTINGS launched DevelopmentSettingsDashboardActivity");
                return "OK OPEN_DEV_SETTINGS";
            } catch (Throwable primaryErr) {
                Intent fallback = new Intent(Settings.ACTION_APPLICATION_DEVELOPMENT_SETTINGS);
                fallback.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TOP);
                mContext.startActivity(fallback);
                Slog.i(TAG, "OPEN_DEV_SETTINGS launched via fallback action");
                return "OK OPEN_DEV_SETTINGS";
            }
        } catch (Throwable t) {
            Slog.w(TAG, "OPEN_DEV_SETTINGS failed: " + t.getMessage());
            return "ERR OPEN_DEV_SETTINGS " + t.getClass().getSimpleName();
        }
    }

    private String clearAllAppLocks() {
        int cleared = 0;
        for (String pkg : new java.util.ArrayList<>(mLockedPackages)) {
            setAppBackgroundLock(pkg, false);
            cleared++;
        }
        mLockedPackages.clear();
        Slog.i(TAG, "CLEAR_ALL_LOCKS cleared=" + cleared);
        return "OK CLEAR_ALL_LOCKS " + cleared;
    }

    private String listLockedApps() {
        StringBuilder sb = new StringBuilder("OK LOCK_LIST ");
        boolean first = true;
        for (String pkg : mLockedPackages) {
            if (!first) sb.append(',');
            sb.append(pkg);
            first = false;
        }
        return sb.toString();
    }

    private String reclaimMemory(String targetPkg) {
        if (targetPkg != null && !targetPkg.isEmpty()) {
            if (!isValidPackageName(targetPkg)) {
                return "ERR RECLAIM_MEM INVALID_PKG";
            }
            if (mLockedPackages.contains(targetPkg)) {
                Slog.i(TAG, "RECLAIM_MEM skipped locked pkg=" + targetPkg);
                return "OK RECLAIM_MEM skipped_locked=1";
            }
        }

        int trimmed = 0;
        int skippedLocked = 0;
        try {
            ActivityManager am = (ActivityManager) mContext.getSystemService(Context.ACTIVITY_SERVICE);
            Object amSvc = ActivityManager.class.getMethod("getService").invoke(null);
            java.lang.reflect.Method trimMethod = (amSvc != null)
                    ? amSvc.getClass().getMethod("setProcessMemoryTrimLevel", String.class, int.class, int.class)
                    : null;
            List<ActivityManager.RunningAppProcessInfo> procs = (am != null) ? am.getRunningAppProcesses() : null;

            if (procs != null && trimMethod != null) {
                int level = (targetPkg != null && !targetPkg.isEmpty())
                        ? ComponentCallbacks2.TRIM_MEMORY_MODERATE
                        : ComponentCallbacks2.TRIM_MEMORY_COMPLETE;

                for (ActivityManager.RunningAppProcessInfo p : procs) {
                    if (p == null || p.pkgList == null || p.pkgList.length == 0) continue;

                    boolean isProtected = false;
                    boolean isLocked = false;
                    boolean matchesTarget = (targetPkg == null || targetPkg.isEmpty());
                    for (String pk : p.pkgList) {
                        if (isProtectedCorePackage(pk)) isProtected = true;
                        if (mLockedPackages.contains(pk)) isLocked = true;
                        if (targetPkg != null && targetPkg.equals(pk)) matchesTarget = true;
                    }
                    if (!matchesTarget || isProtected) continue;
                    if (isLocked) {
                        skippedLocked++;
                        continue;
                    }
                    if ((targetPkg == null || targetPkg.isEmpty())
                            && p.importance <= ActivityManager.RunningAppProcessInfo.IMPORTANCE_FOREGROUND_SERVICE) {
                        continue;
                    }
                    try {
                        trimMethod.invoke(amSvc, p.processName, p.uid, level);
                        trimmed++;
                    } catch (Throwable ignored) {
                    }
                }
            }
        } catch (Throwable t) {
            Slog.w(TAG, "RECLAIM_MEM trim failed: " + t.getMessage());
        }

        try {
            Class<?> sp = Class.forName("android.os.SystemProperties");
            sp.getMethod("set", String.class, String.class).invoke(null, "vendor.openwsa.reclaim_mem", "1");
        } catch (Throwable ignored) {
        }

        Slog.i(TAG, "RECLAIM_MEM target=" + (targetPkg == null || targetPkg.isEmpty() ? "*" : targetPkg)
                + " trimmed=" + trimmed + " lockedSkipped=" + skippedLocked);
        return "OK RECLAIM_MEM trimmed=" + trimmed + " lockedSkipped=" + skippedLocked;
    }

    private String handleSyncLocale(String rawTag) {
        if (rawTag == null) {
            return "ERR LOCALE EMPTY";
        }
        String tag = rawTag.trim().replace('_', '-');
        if (tag.isEmpty() || tag.length() > 35 || !tag.matches("[A-Za-z]{2,3}(-[A-Za-z0-9]{2,8})*")) {
            return "ERR LOCALE INVALID";
        }
        // Normalize Chinese BCP-47 tags to include explicit Hans/Hant script subtag (Android 7+ standard)
        if ("zh-CN".equalsIgnoreCase(tag)) tag = "zh-Hans-CN";
        else if ("zh-SG".equalsIgnoreCase(tag)) tag = "zh-Hans-SG";
        else if ("zh-TW".equalsIgnoreCase(tag)) tag = "zh-Hant-TW";
        else if ("zh-HK".equalsIgnoreCase(tag)) tag = "zh-Hant-HK";
        else if ("zh-MO".equalsIgnoreCase(tag)) tag = "zh-Hant-MO";
        try {
            String persistLocale = "";
            try {
                Class<?> sp = Class.forName("android.os.SystemProperties");
                Object v = sp.getMethod("get", String.class, String.class).invoke(null, "persist.sys.locale", "");
                if (v instanceof String) {
                    persistLocale = ((String) v).trim();
                }
            } catch (Throwable ignored) {
            }

            String lastHostLocale = "";
            try {
                String saved = Settings.Global.getString(mContext.getContentResolver(), "openwsa_last_host_locale");
                if (saved != null) {
                    lastHostLocale = saved.trim();
                }
            } catch (Throwable ignored) {
            }

            // Respect user's manual Android locale override once initialized; sync automatically on fresh
            // boot/reset (empty persist.sys.locale) OR whenever Windows host language itself changes.
            if (!persistLocale.isEmpty() && tag.equalsIgnoreCase(lastHostLocale) && tag.equalsIgnoreCase(persistLocale)) {
                return "OK LOCALE UNCHANGED " + persistLocale;
            }

            android.os.LocaleList targetList = android.os.LocaleList.forLanguageTags(tag);
            if (targetList == null || targetList.isEmpty()) {
                return "ERR LOCALE PARSE";
            }
            Object amSvc = ActivityManager.class.getMethod("getService").invoke(null);
            if (amSvc == null) {
                return "ERR LOCALE NO_AM";
            }
            android.content.res.Configuration cfg =
                    (android.content.res.Configuration) amSvc.getClass().getMethod("getConfiguration").invoke(amSvc);
            if (cfg == null) {
                return "ERR LOCALE NO_CFG";
            }
            cfg.setLocales(targetList);
            try {
                java.lang.reflect.Field f = cfg.getClass().getField("userSetLocale");
                f.setBoolean(cfg, true);
            } catch (Throwable ignored) {
            }
            amSvc.getClass()
                    .getMethod("updatePersistentConfiguration", android.content.res.Configuration.class)
                    .invoke(amSvc, cfg);
            try {
                Settings.Global.putString(mContext.getContentResolver(), "openwsa_last_host_locale", tag);
            } catch (Throwable ignored) {
            }
            // Refresh Android 15 SafetyCenter sources so any cached boot-time English issue cards
            // (e.g. Security updates) immediately re-render in the newly synced locale.
            try {
                Object scm = mContext.getSystemService("safety_center");
                if (scm != null) {
                    scm.getClass().getMethod("refreshSafetySources", int.class).invoke(scm, 600 /* REFRESH_REASON_OTHER */);
                }
            } catch (Throwable ignored) {
            }
            Slog.i(TAG, "Synced Windows host locale -> Android: " + tag + " (prev=" + persistLocale + ")");
            return "OK LOCALE " + tag;
        } catch (Throwable t) {
            Slog.w(TAG, "LOCALE sync failed for " + tag, t);
            return "ERR LOCALE " + t.getClass().getSimpleName();
        }
    }

    private String handleHostLocation(String argLine) {
        if (argLine == null || argLine.trim().isEmpty()) {
            return "ERR LOC ARGS";
        }
        String[] p = argLine.trim().split("\\s+");
        if (p.length < 2) {
            return "ERR LOC ARGS";
        }
        try {
            double lat = Double.parseDouble(p[0]);
            double lon = Double.parseDouble(p[1]);
            double alt = p.length >= 3 ? Double.parseDouble(p[2]) : 0.0;
            float acc = p.length >= 4 ? (float) Double.parseDouble(p[3]) : 15.0f;
            float spd = p.length >= 5 ? (float) Double.parseDouble(p[4]) : 0.0f;
            float brg = p.length >= 6 ? (float) Double.parseDouble(p[5]) : 0.0f;
            long epochMs = p.length >= 7 ? Long.parseLong(p[6]) : System.currentTimeMillis();
            if (acc <= 0.0f || Float.isNaN(acc)) acc = 15.0f;

            long elapsedNanos = SystemClock.elapsedRealtimeNanos();
            boolean injectedAny = false;

            // 1. Primary path: forward genuine hardware GPS fix to OpenWSA open-source IGnss V3 HAL (UDP 127.0.0.1:58533)
            try (java.net.DatagramSocket ds = new java.net.DatagramSocket()) {
                String payload = "LOC " + lat + " " + lon + " " + alt + " " + acc + " " + spd + " " + brg + " " + epochMs;
                byte[] bytes = payload.getBytes(StandardCharsets.UTF_8);
                java.net.DatagramPacket dp = new java.net.DatagramPacket(
                        bytes, bytes.length, InetAddress.getByName("127.0.0.1"), 58533);
                ds.send(dp);
                injectedAny = true;
            } catch (Throwable t) {
                Slog.w(TAG, "GNSS HAL UDP forward failed: " + t.getMessage());
            }

            // 2. Secondary path: also feed LocationManager.injectLocation if available
            try {
                Object lm = mContext.getSystemService("location");
                if (lm != null) {
                    java.lang.reflect.Method injectMethod =
                            lm.getClass().getMethod("injectLocation", android.location.Location.class);
                    for (String provider : new String[] { "gps", "fused" }) {
                        try {
                            android.location.Location loc = new android.location.Location(provider);
                            loc.setLatitude(lat);
                            loc.setLongitude(lon);
                            if (!Double.isNaN(alt) && alt != 0.0) loc.setAltitude(alt);
                            loc.setAccuracy(acc);
                            if (!Float.isNaN(spd) && spd >= 0.0f) loc.setSpeed(spd);
                            if (!Float.isNaN(brg) && brg >= 0.0f) loc.setBearing(brg);
                            loc.setTime(epochMs);
                            loc.setElapsedRealtimeNanos(elapsedNanos);
                            Object res = injectMethod.invoke(lm, loc);
                            if (res instanceof Boolean && ((Boolean) res)) {
                                injectedAny = true;
                            }
                        } catch (Throwable ignored) {
                        }
                    }
                }
            } catch (Throwable ignored) {
            }

            mHostLocationActive = true;
            mLastHostLat = lat;
            mLastHostLon = lon;
            mLastHostLocTimeMs = epochMs;
            mHostLocInjectCount++;
            if (mHostLocInjectCount == 1 || (mHostLocInjectCount % 20 == 0)) {
                Slog.i(TAG, "Injected Windows host location #" + mHostLocInjectCount
                        + " lat=" + lat + " lon=" + lon + " acc=" + acc + " ok=" + injectedAny);
            }
            return "OK LOC " + (injectedAny ? 1 : 0);
        } catch (Throwable t) {
            Slog.w(TAG, "LOC inject failed: " + t.getMessage());
            return "ERR LOC " + t.getClass().getSimpleName();
        }
    }

    private String handleHostLocationOff() {
        mHostLocationActive = false;
        Slog.i(TAG, "Host location sync disabled (LOC_OFF)");
        return "OK LOC_OFF";
    }

    private String buildLocationStatus() {
        return "LOC_STATUS active=" + (mHostLocationActive ? 1 : 0)
                + " count=" + mHostLocInjectCount
                + " lat=" + mLastHostLat
                + " lon=" + mLastHostLon
                + " timeMs=" + mLastHostLocTimeMs;
    }

    private String handleAuthResult(long reqId, String result) {
        IBiometricSysuiReceiver receiver = mPendingAuth.remove(reqId);
        if (receiver == null) {
            return "ERR NO_PENDING_AUTH";
        }
        try {
            if ("ok".equalsIgnoreCase(result)) {
                receiver.onDialogDismissed(1, null);
            } else if ("cancel".equalsIgnoreCase(result)) {
                receiver.onDialogDismissed(3, null);
            } else {
                receiver.onDialogDismissed(5, null);
            }
            return "OK AUTH_RES " + reqId;
        } catch (Throwable t) {
            return "ERR AUTH_RES " + t.getClass().getSimpleName();
        }
    }

    private void broadcastLine(String line) {
        mBroadcastExec.execute(() -> {
            for (Client c : mClients) {
                if (c.subscribed) {
                    c.send(line);
                }
            }
        });
    }

    private void serverLoop() {
        try (ServerSocket server = new ServerSocket(TCP_PORT, 16, InetAddress.getByName("0.0.0.0"))) {
            server.setReuseAddress(true);
            Slog.i(TAG, "OpenWsaSysUiBridge listening on TCP " + TCP_PORT);
            while (true) {
                Socket sock = server.accept();
                sock.setTcpNoDelay(true);
                Client client = new Client(sock);
                mClients.add(client);
                Thread t = new Thread(client::run, "OpenWsaSysUiClient");
                t.setDaemon(true);
                t.start();
            }
        } catch (Throwable t) {
            Slog.e(TAG, "Bridge server loop stopped", t);
        }
    }

    private final class Client {
        private final Socket mSocket;
        private final BufferedReader mIn;
        private final PrintWriter mOut;
        volatile boolean subscribed;

        Client(Socket socket) throws Exception {
            mSocket = socket;
            mIn = new BufferedReader(new InputStreamReader(socket.getInputStream(), StandardCharsets.UTF_8));
            mOut = new PrintWriter(new OutputStreamWriter(socket.getOutputStream(), StandardCharsets.UTF_8), true);
        }

        synchronized void send(String line) {
            try {
                mOut.println(line);
            } catch (Throwable t) {
                close();
            }
        }

        void close() {
            try { mSocket.close(); } catch (Throwable ignored) {}
            mClients.remove(this);
        }

        void run() {
            try {
                String line;
                while ((line = mIn.readLine()) != null) {
                    String cmd = line.trim();
                    if (cmd.isEmpty()) continue;

                    if ("PING".equals(cmd)) {
                        send("PONG");
                    } else if ("SUB".equals(cmd)) {
                        subscribed = true;
                        send("OK SUB");
                        send("STATUS " + buildStatusJson());
                        send(buildKeyguardLine());
                        send("MEDIA " + mLastMediaJson);
                        send("PRIVACY " + buildPrivacyJson());
                    } else if ("KEYGUARD_STATUS".equals(cmd)) {
                        send(buildKeyguardLine());
                    } else if ("LOCK_NOW".equals(cmd)) {
                        KeyguardService.lockNow(mContext, "host_idle_timeout");
                        boolean shown = KeyguardService.showKeyguardActivity(mContext);
                        send("OK LOCK_NOW " + (shown ? 1 : 0));
                        broadcastLine(buildKeyguardLine());
                    } else if ("SHOW_KEYGUARD".equals(cmd)) {
                        boolean shown = KeyguardService.showKeyguardActivity(mContext);
                        send("OK SHOW_KEYGUARD " + (shown ? 1 : 0));
                    } else if (cmd.startsWith("KG_PTR ")) {
                        String[] p = cmd.split("\\s+");
                        if (p.length >= 4) {
                            try {
                                int act = Integer.parseInt(p[1]);
                                float nx = Float.parseFloat(p[2]);
                                float ny = Float.parseFloat(p[3]);
                                com.android.systemui.keyguard.OpenWsaKeyguardActivity.injectNormalizedPointer(act, nx, ny);
                            } catch (Throwable ignored) {
                            }
                        }
                    } else if (cmd.startsWith("KG_KEY ")) {
                        String[] p = cmd.split("\\s+");
                        if (p.length >= 3) {
                            try {
                                int vk = Integer.parseInt(p[1]);
                                int cp = Integer.parseInt(p[2]);
                                com.android.systemui.keyguard.OpenWsaKeyguardActivity.injectHostKey(vk, cp);
                            } catch (Throwable ignored) {
                            }
                        }
                    } else if ("STATUS".equals(cmd)) {
                        send("STATUS " + buildStatusJson());
                    } else if ("PRIVACY".equals(cmd)) {
                        send("PRIVACY " + buildPrivacyJson());
                    } else if ("MEM".equals(cmd)) {
                        long pss = Debug.getPss();
                        long heapKb = (Runtime.getRuntime().totalMemory() - Runtime.getRuntime().freeMemory()) / 1024L;
                        send("MEM pssKb=" + pss + " heapKb=" + heapKb);
                    } else if (cmd.startsWith("THEME ")) {
                        String[] p = cmd.split("\\s+");
                        String hex = (p.length >= 2 && !"keep".equalsIgnoreCase(p[1])) ? p[1] : null;
                        Boolean dark = null;
                        if (p.length >= 3) {
                            if ("dark".equalsIgnoreCase(p[2]) || "1".equals(p[2])) dark = Boolean.TRUE;
                            else if ("light".equalsIgnoreCase(p[2]) || "0".equals(p[2])) dark = Boolean.FALSE;
                        }
                        boolean ok = mTheme.applyTheme(hex, dark);
                        send((ok ? "OK THEME " : "ERR THEME ") + mTheme.getCurrentAccentHex() + " " + (mTheme.isDarkMode() ? "dark" : "light"));
                        if (ok) broadcastLine("STATUS " + buildStatusJson());
                    } else if (cmd.startsWith("AIRPLANE ")) {
                        String arg = cmd.substring(9).trim();
                        boolean on = "1".equals(arg) || "on".equalsIgnoreCase(arg) || "true".equalsIgnoreCase(arg);
                        send(setAirplaneMode(on));
                    } else if (cmd.startsWith("WIFI ")) {
                        String arg = cmd.substring(5).trim();
                        boolean on = "1".equals(arg) || "on".equalsIgnoreCase(arg) || "true".equalsIgnoreCase(arg);
                        send(setWifiEnabledFromHost(on));
                    } else if (cmd.startsWith("SCREEN_READER ")) {
                        String arg = cmd.substring(14).trim();
                        boolean on = "1".equals(arg) || "on".equalsIgnoreCase(arg) || "true".equalsIgnoreCase(arg);
                        send(setScreenReader(on));
                    } else if (cmd.startsWith("LOCALE ")) {
                        send(handleSyncLocale(cmd.substring(7).trim()));
                    } else if (cmd.startsWith("LOC ")) {
                        send(handleHostLocation(cmd.substring(4).trim()));
                    } else if ("LOC_OFF".equals(cmd)) {
                        send(handleHostLocationOff());
                    } else if ("LOC_STATUS".equals(cmd)) {
                        send(buildLocationStatus());
                    } else if (cmd.startsWith("VOL ")) {
                        String[] p = cmd.split("\\s+");
                        if (p.length >= 2) {
                            int pct = Integer.parseInt(p[1]);
                            boolean muted = p.length >= 3 && ("1".equals(p[2]) || "true".equalsIgnoreCase(p[2]));
                            mVolume.applyHostVolume(pct, muted);
                            send("OK VOL " + pct + " " + (muted ? 1 : 0));
                        } else {
                            send("ERR VOL_ARGS");
                        }
                    } else if (cmd.startsWith("MEDIA_CMD ")) {
                        send(dispatchMediaCommand(cmd.substring(10).trim()));
                    } else if ("MEDIA_SELFTEST".equals(cmd)) {
                        send(runMediaSelfTest());
                    } else if (cmd.startsWith("AUTH_RES ")) {
                        String[] p = cmd.split("\\s+");
                        if (p.length >= 3) {
                            send(handleAuthResult(Long.parseLong(p[1]), p[2]));
                        } else {
                            send("ERR AUTH_ARGS");
                        }
                    } else if (cmd.startsWith("LOCK_APP ")) {
                        String[] p = cmd.split("\\s+");
                        if (p.length >= 3) {
                            boolean lock = "1".equals(p[2]) || "on".equalsIgnoreCase(p[2]) || "true".equalsIgnoreCase(p[2]);
                            send(setAppBackgroundLock(p[1], lock));
                        } else {
                            send("ERR LOCK_ARGS");
                        }
                    } else if ("LOCK_LIST".equals(cmd)) {
                        send(listLockedApps());
                    } else if ("CLEAR_ALL_LOCKS".equals(cmd)) {
                        send(clearAllAppLocks());
                    } else if ("OPEN_DEV_SETTINGS".equals(cmd)) {
                        send(openDevSettings());
                    } else if ("RECLAIM_MEM".equals(cmd) || cmd.startsWith("RECLAIM_MEM ")) {
                        String target = cmd.length() > 11 ? cmd.substring(11).trim() : "";
                        send(reclaimMemory(target));
                    } else if ("QUIT".equals(cmd)) {
                        send("OK BYE");
                        break;
                    } else {
                        send("ERR UNKNOWN");
                    }
                }
            } catch (Throwable ignored) {
            } finally {
                close();
            }
        }
    }
}
