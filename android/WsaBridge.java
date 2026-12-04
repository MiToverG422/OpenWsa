package com.android.server.adb;

import android.app.ActivityManager;
import android.app.ActivityOptions;
import android.app.AlarmManager;
import android.app.UiModeManager;
import android.content.BroadcastReceiver;
import android.content.ContentResolver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.pm.ResolveInfo;
import android.content.res.Configuration;
import android.content.res.Resources;
import android.database.ContentObserver;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.PaintFlagsDrawFilter;
import android.graphics.Rect;
import android.graphics.drawable.Drawable;
import android.net.Uri;
import android.net.ConnectivityManager;
import android.net.LinkProperties;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.os.Binder;
import android.os.Bundle;
import android.os.PowerManager;
import android.os.SystemClock;
import android.util.Log;
import android.os.Handler;
import android.os.Looper;
import android.os.Process;
import android.os.UserHandle;
import android.provider.Settings;
import android.util.Base64;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.BufferedReader;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.InputStreamReader;
import java.io.OutputStreamWriter;
import java.io.PrintWriter;
import java.lang.reflect.Method;
import java.net.DatagramPacket;
import java.net.DatagramSocket;
import java.net.InetAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Comparator;
import java.util.HashSet;
import java.util.List;
import java.util.UUID;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * Zero-polling control bridge between OpenWsaSettings (Windows host) and system_server.
 * Runs inside system_server (dedicated classes4.dex), independent of adbd.
 *
 * Pushes:
 *   STATE ADB=<0|1> DEV=<0|1>   (Settings.Global ContentObserver)
 *   APPS_CHANGED                (PackageManager install/update/uninstall broadcasts, debounced)
 */
public final class WsaBridge {
    private static final String KEY_ADB = "adb_enabled";
    private static final String KEY_DEV = "development_settings_enabled";
    private static final String WSA_IME_ID =
            "com.microsoft.windows.userapp/com.microsoft.windows.input.MicrosoftInputMethod";
    private static final int TCP_PORT = 58528;
    private static final int UDP_PORT = 58529;
    private static final String PROBE = "WSA-BRIDGE?";
    private static final String PROBE_REPLY = "WSA-BRIDGE!" + TCP_PORT;
    private static final String TAG = "WsaBridge";
    private static final long NETFIX_MIN_INTERVAL_MS = 8000;
    private static final long NETWORK_GUARD_INTERVAL_MS = 30000;
    private static final long DNS_GUARD_INTERVAL_MS = 120000;
    private static final Object NETFIX_LOCK = new Object();

    private static volatile long sLastNetFixMs;
    private static volatile long sLastDnsProbeMs;
    private static volatile boolean sLastHealthy = true;

    private static final Object LOCK = new Object();
    private static final CopyOnWriteArrayList<Client> CLIENTS = new CopyOnWriteArrayList<>();
    private static final ExecutorService BROADCAST = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "WsaBridgeBroadcast");
        t.setDaemon(true);
        return t;
    });

    private static Context sContext;
    private static ContentResolver sResolver;
    private static Handler sMainHandler;
    private static boolean sStarted;
    private static volatile NativeTasks sNativeTasks;

    public interface NativeTasks {
        String snapshot() throws Exception;
        boolean control(int taskId, boolean close) throws Exception;
        int displayForVisibleTask(int taskId) throws Exception;
    }

    public static void setNativeTasks(NativeTasks tasks) {
        sNativeTasks = tasks;
    }

    static int displayForVisibleTask(int taskId) {
        NativeTasks tasks = sNativeTasks;
        if (taskId <= 2 || tasks == null) return -1;
        try {
            return tasks.displayForVisibleTask(taskId);
        } catch (Exception unavailable) {
            return -1;
        }
    }

    public static void notifyNativeTasksChanged() {
        BROADCAST.execute(() -> {
            for (Client client : CLIENTS) {
                if (client.nativeRelay && client.subscribed) client.sendEvent("TASKS_CHANGED");
            }
        });
    }

    private static final Runnable NOTIFY_APPS_TASK = () ->
            BROADCAST.execute(() -> broadcastLine("APPS_CHANGED"));

    private WsaBridge() {
    }

    public static void startNative(Context context) {
        start(context, true);
    }

    public static void start(Context context) {
        start(context, false);
    }

    private static void start(Context context, boolean nativeRelay) {
        if (context == null) {
            return;
        }
        ContentResolver resolver = context.getContentResolver();
        if (resolver == null) {
            return;
        }
        synchronized (LOCK) {
            if (sStarted) {
                return;
            }
            sContext = context;
            sResolver = resolver;
            sStarted = true;
        }
        initBridge(context, resolver, nativeRelay);
    }

    public static void start(ContentResolver resolver) {
        if (resolver == null) {
            return;
        }
        synchronized (LOCK) {
            if (sStarted) {
                return;
            }
            sResolver = resolver;
            sStarted = true;
        }
        initBridge(null, resolver, false);
    }

    private static void initBridge(Context context, ContentResolver resolver, boolean nativeRelay) {
        Thread server = new Thread(nativeRelay ? WsaBridge::nativeServerLoop : WsaBridge::serverLoop, "WsaBridgeServer");
        server.setDaemon(true);
        server.start();

        if (!nativeRelay) {
            Thread discovery = new Thread(WsaBridge::discoveryLoop, "WsaBridgeDiscovery");
            discovery.setDaemon(true);
            discovery.start();

            Thread networkGuard = new Thread(WsaBridge::networkGuardLoop, "WsaBridgeNetworkGuard");
            networkGuard.setDaemon(true);
            networkGuard.start();
        }
        sMainHandler = new Handler(Looper.getMainLooper());
        // Desktop WSA must never let Android's 15-30s default screen_off_timeout put displays to sleep
        // (ColorFade BLAST + NOT_VISIBLE freezes rendering and breaks touch after Factory Reset!).
        sMainHandler.postDelayed(WsaBridge::ensureDesktopAwake, 1500);
        sMainHandler.postDelayed(WsaBridge::ensureDesktopAwake, 8000);
        ContentObserver observer = new ContentObserver(sMainHandler) {
            @Override
            public void onChange(boolean selfChange, Uri uri) {
                BROADCAST.execute(WsaBridge::broadcastState);
            }
        };
        resolver.registerContentObserver(Settings.Global.getUriFor(KEY_ADB), false, observer);
        resolver.registerContentObserver(Settings.Global.getUriFor(KEY_DEV), false, observer);

        if (context != null) {
            try {
                IntentFilter filter = new IntentFilter();
                filter.addAction(Intent.ACTION_PACKAGE_ADDED);
                filter.addAction(Intent.ACTION_PACKAGE_REMOVED);
                filter.addAction(Intent.ACTION_PACKAGE_REPLACED);
                filter.addAction(Intent.ACTION_PACKAGE_CHANGED);
                filter.addAction(Intent.ACTION_PACKAGE_FULLY_REMOVED);
                filter.addDataScheme("package");

                BroadcastReceiver pkgReceiver = new BroadcastReceiver() {
                    @Override
                    public void onReceive(Context ctx, Intent intent) {
                        if (sMainHandler != null) {
                            sMainHandler.removeCallbacks(NOTIFY_APPS_TASK);
                            sMainHandler.postDelayed(NOTIFY_APPS_TASK, 450);
                        }
                    }
                };
                context.registerReceiver(pkgReceiver, filter, null, sMainHandler);
            } catch (Throwable ignored) {
            }
        }
    }

    static android.os.ParcelFileDescriptor openNativePort(String path) throws Exception {
        android.os.ParcelFileDescriptor port = android.os.ParcelFileDescriptor.open(
                new java.io.File(path), android.os.ParcelFileDescriptor.MODE_READ_WRITE);
        try {
            if (!android.system.OsConstants.S_ISCHR(android.system.Os.fstat(port.getFileDescriptor()).st_mode)) {
                throw new java.io.IOException("Expected a virtio serial character device at " + path);
            }
            return port;
        } catch (Exception error) {
            port.close();
            throw error;
        }
    }

    private static void nativeServerLoop() {
        while (true) {
            try (android.os.ParcelFileDescriptor port = openNativePort("/dev/vport0p1")) {
                Client client = new Client(port, new java.io.FileInputStream(port.getFileDescriptor()),
                        new java.io.FileOutputStream(port.getFileDescriptor()), true);
                CLIENTS.add(client);
                client.run();
            } catch (Exception error) {
                Log.w(TAG, "Unable to open the OpenWsa control port", error);
            }
            SystemClock.sleep(1000);
        }
    }

    private static void serverLoop() {
        while (true) {
            try (ServerSocket server = new ServerSocket()) {
                server.setReuseAddress(true);
                server.bind(new java.net.InetSocketAddress(InetAddress.getByName("0.0.0.0"), TCP_PORT), 128);
                while (true) {
                    Socket socket = null;
                    try {
                        socket = server.accept();
                        socket.setTcpNoDelay(true);
                        Client client = new Client(socket);
                        CLIENTS.add(client);
                        Thread t = new Thread(client::run, "WsaBridgeClient");
                        t.setDaemon(true);
                        t.start();
                    } catch (Throwable clientErr) {
                        if (socket != null) {
                            try {
                                socket.close();
                            } catch (Throwable ignored) {
                            }
                        }
                        if (server.isClosed()) {
                            break;
                        }
                    }
                }
            } catch (Throwable serverErr) {
                Log.w(TAG, "WsaBridgeServer restarting after error", serverErr);
                try {
                    Thread.sleep(500);
                } catch (InterruptedException ie) {
                    Thread.currentThread().interrupt();
                    return;
                }
            }
        }
    }

    private static void discoveryLoop() {
        try (DatagramSocket socket = new DatagramSocket(UDP_PORT)) {
            socket.setReuseAddress(true);
            byte[] buf = new byte[64];
            while (true) {
                DatagramPacket packet = new DatagramPacket(buf, buf.length);
                socket.receive(packet);
                String text = new String(packet.getData(), packet.getOffset(), packet.getLength(),
                        StandardCharsets.US_ASCII).trim();
                if (PROBE.equals(text)) {
                    byte[] reply = PROBE_REPLY.getBytes(StandardCharsets.US_ASCII);
                    socket.send(new DatagramPacket(reply, reply.length,
                            packet.getAddress(), packet.getPort()));
                }
            }
        } catch (Throwable ignored) {
        }
    }

    private static int getGlobal(String key) {
        try {
            return Settings.Global.getInt(sResolver, key, 0);
        } catch (Throwable t) {
            return 0;
        }
    }

    private static void putGlobal(String key, int value) {
        Settings.Global.putInt(sResolver, key, value);
    }

    private static String state() {
        return "STATE ADB=" + (getGlobal(KEY_ADB) != 0 ? 1 : 0)
                + " DEV=" + (getGlobal(KEY_DEV) != 0 ? 1 : 0);
    }

    private static void broadcastLine(String line) {
        for (Client c : CLIENTS) {
            if (c.subscribed) {
                c.sendEvent(line);
            }
        }
    }

    private static void broadcastState() {
        broadcastLine(state());
    }

    // ------------------------------------------------------------------
    // Network self-healing (guest only)
    // ------------------------------------------------------------------

    private static Context appContext() {
        if (sContext != null) {
            return sContext;
        }
        try {
            Class<?> appGlobals = Class.forName("android.app.AppGlobals");
            Object app = appGlobals.getMethod("getInitialApplication").invoke(null);
            if (app instanceof Context) {
                return (Context) app;
            }
        } catch (Throwable ignored) {
        }
        try {
            Class<?> activityThread = Class.forName("android.app.ActivityThread");
            Object app = activityThread.getMethod("currentApplication").invoke(null);
            if (app instanceof Context) {
                return (Context) app;
            }
        } catch (Throwable ignored) {
        }
        return null;
    }

    private static ConnectivityManager connectivityManager() {
        Context context = appContext();
        if (context == null) {
            return null;
        }
        try {
            return (ConnectivityManager) context.getSystemService(Context.CONNECTIVITY_SERVICE);
        } catch (Throwable t) {
            return null;
        }
    }

    private static boolean isNetworkValidated(ConnectivityManager cm, Network network) {
        if (cm == null || network == null) {
            return false;
        }
        try {
            NetworkCapabilities caps = cm.getNetworkCapabilities(network);
            return caps != null && caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED);
        } catch (Throwable t) {
            return false;
        }
    }

    private static int dnsServerCount(ConnectivityManager cm, Network network) {
        if (cm == null || network == null) {
            return 0;
        }
        try {
            LinkProperties lp = cm.getLinkProperties(network);
            return lp == null || lp.getDnsServers() == null ? 0 : lp.getDnsServers().size();
        } catch (Throwable t) {
            return 0;
        }
    }

    private static String networkId(Network network) {
        if (network == null) {
            return "none";
        }
        try {
            return String.valueOf(Network.class.getField("netId").getInt(network));
        } catch (Throwable t) {
            return network.toString();
        }
    }

    private static boolean dnsProbe() {
        try {
            return InetAddress.getAllByName("connectivitycheck.gstatic.com").length > 0;
        } catch (Throwable t) {
            return false;
        }
    }

    private static boolean reportNetworkConnectivity(ConnectivityManager cm, Network network) {
        if (cm == null || network == null) {
            return false;
        }
        try {
            Method m = ConnectivityManager.class.getMethod(
                    "reportNetworkConnectivity", Network.class, boolean.class);
            Object result = m.invoke(cm, network, Boolean.TRUE);
            return result instanceof Boolean && (Boolean) result;
        } catch (Throwable t) {
            return false;
        }
    }

    private static boolean reassessNetwork(ConnectivityManager cm) {
        if (cm == null) {
            return false;
        }
        try {
            Method m = ConnectivityManager.class.getMethod("reassessNetwork");
            m.invoke(cm);
            return true;
        } catch (Throwable t) {
            return false;
        }
    }

    private static String netFix(boolean fromGuard) {
        synchronized (NETFIX_LOCK) {
            long now = SystemClock.elapsedRealtime();
            if (fromGuard && now - sLastNetFixMs < NETFIX_MIN_INTERVAL_MS) {
                return "OK NETFIX SKIP";
            }

            ConnectivityManager cm = connectivityManager();
            if (cm == null) {
                return "ERR NETFIX NO_CM";
            }

            Network network = null;
            try {
                network = cm.getActiveNetwork();
            } catch (Throwable ignored) {
            }

            boolean validated = isNetworkValidated(cm, network);
            int dnsCount = dnsServerCount(cm, network);
            boolean dnsOk = dnsProbe();
            boolean healthy = network != null && validated && dnsOk;

            String action = "none";
            if (!healthy) {
                action = "report";
                if (reportNetworkConnectivity(cm, network)) {
                    action += "+report-ok";
                } else {
                    action += "+report-fail";
                }
                if (reassessNetwork(cm)) {
                    action += "+reassess";
                }
                try {
                    Thread.sleep(350);
                } catch (InterruptedException ignored) {
                    Thread.currentThread().interrupt();
                }
                validated = isNetworkValidated(cm, network);
                dnsCount = dnsServerCount(cm, network);
                dnsOk = dnsProbe();
                healthy = network != null && validated && dnsOk;
            }

            sLastNetFixMs = now;
            if (healthy != sLastHealthy) {
                sLastHealthy = healthy;
                Log.i(TAG, "NETFIX healthy=" + healthy + " action=" + action);
            }

            return "OK NETFIX net=" + networkId(network)
                    + " validated=" + (validated ? 1 : 0)
                    + " dns=" + (dnsOk ? 1 : 0)
                    + " dnsServers=" + dnsCount
                    + " action=" + action;
        }
    }

    private static void networkGuardLoop() {
        while (true) {
            try {
                Thread.sleep(NETWORK_GUARD_INTERVAL_MS);
            } catch (InterruptedException ignored) {
                Thread.currentThread().interrupt();
                return;
            }

            try {
                ConnectivityManager cm = connectivityManager();
                if (cm == null) {
                    continue;
                }
                Network network = cm.getActiveNetwork();
                boolean validated = isNetworkValidated(cm, network);
                long now = SystemClock.elapsedRealtime();
                boolean dnsOk = true;
                if (now - sLastDnsProbeMs >= DNS_GUARD_INTERVAL_MS) {
                    sLastDnsProbeMs = now;
                    dnsOk = dnsProbe();
                }
                int dnsCount = dnsServerCount(cm, network);
                if (network == null || !validated || !dnsOk || dnsCount == 0) {
                    Log.i(TAG, "NETGUARD network=" + networkId(network)
                            + " validated=" + (validated ? 1 : 0)
                            + " dns=" + (dnsOk ? 1 : 0)
                            + " dnsServers=" + dnsCount);
                    netFix(true);
                }
            } catch (Throwable t) {
                Log.i(TAG, "NETGUARD error " + t.getClass().getSimpleName());
            }
        }
    }

    private static long queryAppStorageBytes(PackageManager pm, ApplicationInfo info) {
        try {
            Object storageStatsMgr = sContext.getSystemService("storagestats");
            if (storageStatsMgr != null) {
                java.lang.reflect.Field uuidField = ApplicationInfo.class.getField("storageUuid");
                UUID uuid = (UUID) uuidField.get(info);
                Method query = storageStatsMgr.getClass().getMethod(
                        "queryStatsForPackage", UUID.class, String.class, UserHandle.class);
                Object stats = query.invoke(storageStatsMgr, uuid, info.packageName, Process.myUserHandle());
                if (stats != null) {
                    long appBytes = (Long) stats.getClass().getMethod("getAppBytes").invoke(stats);
                    long dataBytes = (Long) stats.getClass().getMethod("getDataBytes").invoke(stats);
                    long cacheBytes = (Long) stats.getClass().getMethod("getCacheBytes").invoke(stats);
                    long total = appBytes + dataBytes + cacheBytes;
                    if (total > 0) {
                        return total;
                    }
                }
            }
        } catch (Throwable ignored) {
        }
        try {
            if (info.sourceDir != null) {
                File apk = new File(info.sourceDir);
                File parent = apk.getParentFile();
                if (parent != null && parent.isDirectory()) {
                    return dirSize(parent);
                }
                return apk.length();
            }
        } catch (Throwable ignored) {
        }
        return 0;
    }

    private static long dirSize(File f) {
        long sum = 0;
        if (f == null || !f.exists()) {
            return 0;
        }
        if (f.isFile()) {
            return f.length();
        }
        File[] children = f.listFiles();
        if (children != null) {
            for (File c : children) {
                sum += dirSize(c);
            }
        }
        return sum;
    }

    private static String renderIconBase64(PackageManager pm, ApplicationInfo info, int iconRes) {
        try {
            Drawable d = null;
            int resId = (iconRes != 0) ? iconRes : info.icon;
            if (resId != 0 && sContext != null && info.packageName != null) {
                // Resolve via a 640dpi (XXXHIGH) Configuration context so AdaptiveIconDrawable
                // and LayerDrawable inflate nested foreground/background bitmaps from xxxhdpi
                // instead of WSA's lower default display density (220dpi).
                try {
                    Context pkgCtx = sContext.createPackageContext(info.packageName, 0);
                    if (pkgCtx != null && pkgCtx.getResources() != null) {
                        Configuration cfg = new Configuration(pkgCtx.getResources().getConfiguration());
                        cfg.densityDpi = 640; // DisplayMetrics.DENSITY_XXXHIGH
                        Context hiCtx = pkgCtx.createConfigurationContext(cfg);
                        if (hiCtx != null && hiCtx.getResources() != null) {
                            d = hiCtx.getResources().getDrawableForDensity(resId, 640, hiCtx.getTheme());
                        }
                    }
                } catch (Throwable ignored) {
                }
            }
            if (d == null && resId != 0) {
                try {
                    Resources res = pm.getResourcesForApplication(info);
                    if (res != null) {
                        d = res.getDrawableForDensity(resId, 640, null);
                    }
                } catch (Throwable ignored) {
                }
            }
            if (d == null) {
                d = info.loadIcon(pm);
            }
            if (d == null) {
                return "";
            }
            d.setFilterBitmap(true);
            d.setDither(true);
            final int size = 256;
            Bitmap bmp = Bitmap.createBitmap(size, size, Bitmap.Config.ARGB_8888);
            bmp.setDensity(640);
            Canvas canvas = new Canvas(bmp);
            canvas.setDrawFilter(new PaintFlagsDrawFilter(
                    0, Paint.ANTI_ALIAS_FLAG | Paint.FILTER_BITMAP_FLAG));
            int iw = d.getIntrinsicWidth();
            int ih = d.getIntrinsicHeight();
            if (iw > 0 && ih > 0 && iw != ih) {
                if (iw > ih) {
                    int h = Math.max(1, (size * ih) / iw);
                    int top = (size - h) / 2;
                    d.setBounds(0, top, size, top + h);
                } else {
                    int w = Math.max(1, (size * iw) / ih);
                    int left = (size - w) / 2;
                    d.setBounds(left, 0, left + w, size);
                }
            } else {
                d.setBounds(0, 0, size, size);
            }
            d.draw(canvas);
            ByteArrayOutputStream baos = new ByteArrayOutputStream();
            bmp.compress(Bitmap.CompressFormat.PNG, 100, baos);
            bmp.recycle();
            return Base64.encodeToString(baos.toByteArray(), Base64.NO_WRAP);
        } catch (Throwable t) {
            return "";
        }
    }

    private static String listAppsJson(boolean includeIcons) {
        if (sContext == null) {
            return "ERR NO_CONTEXT";
        }
        try {
            PackageManager pm = sContext.getPackageManager();
            // Include MATCH_DIRECT_BOOT_AWARE | MATCH_DIRECT_BOOT_UNAWARE (API 24+ 0x00080000 | 0x00040000)
            // so early-boot queries return all installed apps without needing extra user-unlock listeners.
            final int queryFlags = 0x00080000 | 0x00040000;
            Intent intent = new Intent(Intent.ACTION_MAIN, null);
            intent.addCategory(Intent.CATEGORY_LAUNCHER);
            List<ResolveInfo> resolved = pm.queryIntentActivities(intent, queryFlags);
            HashSet<String> seen = new HashSet<>();
            List<JSONObject> rows = new ArrayList<>();
            for (ResolveInfo ri : resolved) {
                if (ri == null || ri.activityInfo == null || ri.activityInfo.applicationInfo == null) {
                    continue;
                }
                ApplicationInfo ai = ri.activityInfo.applicationInfo;
                String pkg = ai.packageName;
                if (pkg == null || seen.contains(pkg) || !ai.enabled) {
                    continue;
                }
                seen.add(pkg);
                JSONObject obj = new JSONObject();
                obj.put("pkg", pkg);
                CharSequence labelCs = ai.loadLabel(pm);
                obj.put("label", labelCs != null ? labelCs.toString() : pkg);
                String ver = "";
                try {
                    PackageInfo pi = pm.getPackageInfo(pkg, queryFlags);
                    if (pi != null && pi.versionName != null) {
                        ver = pi.versionName;
                    }
                } catch (Throwable ignored) {
                }
                obj.put("ver", ver);
                obj.put("bytes", queryAppStorageBytes(pm, ai));
                obj.put("system", (ai.flags & ApplicationInfo.FLAG_SYSTEM) != 0);
                if (includeIcons) {
                    // Always prefer the package's primary launcher activity icon (or ApplicationInfo.icon)
                    // instead of whichever CATEGORY_LAUNCHER activity happens to appear first (for example,
                    // Google App registers VoiceSearchActivity with a microphone icon alongside SearchActivity!).
                    int iconRes = ai.icon;
                    try {
                        Intent launch = pm.getLaunchIntentForPackage(pkg);
                        if (launch != null) {
                            ResolveInfo primaryRi = pm.resolveActivity(launch, queryFlags);
                            if (primaryRi != null && primaryRi.activityInfo != null) {
                                String actName = primaryRi.activityInfo.name != null ? primaryRi.activityInfo.name : "";
                                int primaryIcon = primaryRi.getIconResource();
                                if (primaryIcon != 0
                                        && actName.indexOf("Voice") < 0
                                        && actName.indexOf("voice") < 0) {
                                    iconRes = primaryIcon;
                                }
                            }
                        }
                    } catch (Throwable ignored) {
                    }
                    if (iconRes == 0) {
                        iconRes = ri.getIconResource();
                    }
                    obj.put("icon", renderIconBase64(pm, ai, iconRes));
                }
                rows.add(obj);
            }
            Collections.sort(rows, new Comparator<JSONObject>() {
                @Override
                public int compare(JSONObject a, JSONObject b) {
                    return a.optString("label").compareToIgnoreCase(b.optString("label"));
                }
            });
            JSONArray arr = new JSONArray();
            for (JSONObject r : rows) {
                arr.put(r);
            }
            return "APPS_JSON " + arr.toString();
        } catch (Throwable t) {
            return "ERR APPS " + t.getClass().getSimpleName();
        }
    }

    private static String forceStopApp(String pkg) {
        if (sContext == null || pkg.isEmpty()) {
            return "ERR ARGS";
        }
        try {
            ActivityManager am = (ActivityManager) sContext.getSystemService(Context.ACTIVITY_SERVICE);
            Method m = ActivityManager.class.getMethod("forceStopPackage", String.class);
            m.invoke(am, pkg);
            return "OK STOP " + pkg;
        } catch (Throwable t) {
            return "ERR STOP " + t.getClass().getSimpleName();
        }
    }

    private static String openAppSettings(String pkg) {
        if (sContext == null || pkg.isEmpty()) {
            return "ERR ARGS";
        }
        try {
            Intent intent = new Intent(Settings.ACTION_APPLICATION_DETAILS_SETTINGS,
                    Uri.fromParts("package", pkg, null));
            intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
            sContext.startActivity(intent);
            return "OK SETTINGS " + pkg;
        } catch (Throwable t) {
            return "ERR SETTINGS " + t.getClass().getSimpleName();
        }
    }

    private static void ensureDesktopAwake() {
        long ident = Binder.clearCallingIdentity();
        try {
            if (sResolver != null) {
                // Preserve user's chosen Settings.System.SCREEN_OFF_TIMEOUT (used by OpenWSA desktop
                // all-windows-closed auto-lock countdown!). Only restore sensible 30s default if an older
                // build previously forced Integer.MAX_VALUE (>= 24h). STAY_ON_WHILE_PLUGGED_IN=7 keeps
                // the virtual display awake while windows are open without overriding SCREEN_OFF_TIMEOUT!
                try {
                    int curTimeout = Settings.System.getInt(sResolver, Settings.System.SCREEN_OFF_TIMEOUT, 30000);
                    if (curTimeout >= 86400000 || curTimeout < 5000) {
                        Settings.System.putInt(sResolver, Settings.System.SCREEN_OFF_TIMEOUT, 30000);
                    }
                } catch (Throwable ignored) {
                }
                try {
                    int curStayOn = Settings.Global.getInt(sResolver, Settings.Global.STAY_ON_WHILE_PLUGGED_IN, 0);
                    if (curStayOn != 7) {
                        Settings.Global.putInt(sResolver, Settings.Global.STAY_ON_WHILE_PLUGGED_IN, 7);
                    }
                } catch (Throwable ignored) {
                }
                // Restore Opportunistic Private DNS if previously forced off so Google DNS (8.8.8.8 / 8.8.4.4)
                // can upgrade to encrypted DoT and avoid ISP UDP/53 poisoning while keeping custom hostnames intact.
                try {
                    String pdns = Settings.Global.getString(sResolver, "private_dns_mode");
                    if ("off".equals(pdns)) {
                        Settings.Global.putString(sResolver, "private_dns_mode", "opportunistic");
                    }
                } catch (Throwable ignored) {
                }
            }
            ensureWindowsIme();
            Context ctx = appContext();
            if (ctx != null) {
                PowerManager pm = (PowerManager) ctx.getSystemService(Context.POWER_SERVICE);
                if (pm != null && !pm.isInteractive()) {
                    try {
                        PowerManager.class.getMethod("wakeUp", long.class, int.class, String.class)
                                .invoke(pm, SystemClock.uptimeMillis(), 2, "openwsa:desktop");
                    } catch (Throwable ignored) {
                        try {
                            PowerManager.class.getMethod("wakeUp", long.class)
                                    .invoke(pm, SystemClock.uptimeMillis());
                        } catch (Throwable ignored2) {
                        }
                    }
                }
            }
        } catch (Throwable t) {
            Log.w(TAG, "ensureDesktopAwake failed", t);
        } finally {
            Binder.restoreCallingIdentity(ident);
        }
    }

    private static void ensureWindowsIme() {
        if (sResolver == null) {
            return;
        }
        Context ctx = appContext();
        if (ctx == null) {
            return;
        }
        try {
            PackageManager pm = ctx.getPackageManager();
            if (pm == null) {
                return;
            }
            // Verify MicrosoftInputMethod host bridge package is installed before switching.
            pm.getPackageInfo("com.microsoft.windows.userapp", 0);

            String enabled = Settings.Secure.getString(sResolver, Settings.Secure.ENABLED_INPUT_METHODS);
            if (enabled == null || enabled.isEmpty()) {
                Settings.Secure.putString(sResolver, Settings.Secure.ENABLED_INPUT_METHODS, WSA_IME_ID);
            } else if (!enabled.contains(WSA_IME_ID)) {
                Settings.Secure.putString(sResolver, Settings.Secure.ENABLED_INPUT_METHODS,
                        enabled + ":" + WSA_IME_ID);
            }

            String curDefault = Settings.Secure.getString(sResolver, Settings.Secure.DEFAULT_INPUT_METHOD);
            if (!WSA_IME_ID.equals(curDefault)) {
                Settings.Secure.putString(sResolver, Settings.Secure.DEFAULT_INPUT_METHOD, WSA_IME_ID);
                Log.i(TAG, "ensureWindowsIme: switched default_input_method from '" + curDefault + "' -> " + WSA_IME_ID);
            }
            try {
                if (Settings.Secure.getInt(sResolver, "show_ime_with_hard_keyboard", 1) != 0) {
                    Settings.Secure.putInt(sResolver, "show_ime_with_hard_keyboard", 0);
                }
            } catch (Throwable ignored) {
            }
        } catch (Throwable ignored) {
        }
    }

    private static void dismissSwipeKeyguardAfterLaunch(boolean nativeRelay) {
        if (!nativeRelay) return;
        try {
            android.app.KeyguardManager keyguard = sContext.getSystemService(android.app.KeyguardManager.class);
            if (keyguard == null || !keyguard.isKeyguardLocked() || keyguard.isDeviceSecure()
                    || keyguard.isKeyguardSecure()) return;
            // The stock SystemUI owns the dismissal and rechecks its current credential state.
            Object wm = Class.forName("android.view.WindowManagerGlobal")
                    .getMethod("getWindowManagerService").invoke(null);
            Class.forName("android.view.IWindowManager").getMethod("dismissKeyguard",
                    Class.forName("com.android.internal.policy.IKeyguardDismissCallback"), CharSequence.class)
                    .invoke(wm, null, null);
        } catch (ReflectiveOperationException | RuntimeException error) {
            Log.w(TAG, "Unable to dismiss swipe keyguard after app launch", error);
        }
    }

    private static String launchApp(String pkg, boolean nativeRelay) {
        if (sContext == null || pkg.isEmpty()) {
            return "ERR ARGS";
        }
        ensureDesktopAwake();
        try {
            PackageManager pm = sContext.getPackageManager();
            Intent intent = pm.getLaunchIntentForPackage(pkg);
            if (intent == null) {
                return "ERR NO_LAUNCH_INTENT";
            }
            intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
            sContext.startActivity(intent);
            dismissSwipeKeyguardAfterLaunch(nativeRelay);
            return "OK LAUNCH " + pkg;
        } catch (Throwable t) {
            return "ERR LAUNCH " + t.getClass().getSimpleName();
        }
    }

    // ------------------------------------------------------------------
    // VirtualDisplayManager & Host Theme direct in-process system_server helpers
    // (100% independent of adbd / Developer Mode / Root!)
    // ------------------------------------------------------------------

    private static String vdFindDisplay(int targetPort) {
        if (targetPort <= 0) {
            return "ERR ARGS";
        }
        long ident = Binder.clearCallingIdentity();
        try {
            Class<?> dmgCls = Class.forName("android.hardware.display.DisplayManagerGlobal");
            Object dmg = dmgCls.getMethod("getInstance").invoke(null);
            if (dmg == null) {
                return "ERR NO_DMG";
            }
            int[] ids = (int[]) dmgCls.getMethod("getDisplayIds").invoke(dmg);
            if (ids == null) {
                return "ERR NOT_FOUND";
            }
            Method getInfo = dmgCls.getMethod("getDisplayInfo", int.class);
            for (int dispId : ids) {
                if (dispId <= 0) {
                    continue;
                }
                Object di = getInfo.invoke(dmg, dispId);
                if (di == null) {
                    continue;
                }
                Class<?> diCls = di.getClass();
                Object addr = diCls.getField("address").get(di);
                if (addr == null) {
                    continue;
                }
                int port = -1;
                try {
                    Method getPort = addr.getClass().getMethod("getPort");
                    Object pVal = getPort.invoke(addr);
                    if (pVal instanceof Number) {
                        port = ((Number) pVal).intValue();
                    }
                } catch (Throwable ignored) {
                }
                if (port != targetPort) {
                    continue;
                }
                String uniqueId = "";
                try {
                    Object u = diCls.getField("uniqueId").get(di);
                    if (u != null) uniqueId = u.toString();
                } catch (Throwable ignored) {
                }
                long wsaId = 0L;
                if (uniqueId.startsWith("local:")) {
                    try {
                        wsaId = Long.parseUnsignedLong(uniqueId.substring(6));
                    } catch (Throwable ignored) {
                    }
                }
                if (wsaId == 0L) {
                    try {
                        Object pid = addr.getClass().getMethod("getPhysicalDisplayId").invoke(addr);
                        if (pid instanceof Number) {
                            wsaId = ((Number) pid).longValue();
                        }
                    } catch (Throwable ignored) {
                    }
                }
                if (wsaId == 0L) {
                    continue;
                }
                int w = 0;
                int h = 0;
                try {
                    w = ((Number) diCls.getMethod("getNaturalWidth").invoke(di)).intValue();
                    h = ((Number) diCls.getMethod("getNaturalHeight").invoke(di)).intValue();
                } catch (Throwable ignored) {
                    try {
                        w = diCls.getField("logicalWidth").getInt(di);
                        h = diCls.getField("logicalHeight").getInt(di);
                    } catch (Throwable ignored2) {
                    }
                }
                return "OK VD_FIND " + dispId + " " + Long.toUnsignedString(wsaId) + " " + w + " " + h;
            }
            return "ERR NOT_FOUND";
        } catch (Throwable t) {
            return "ERR VD_FIND " + t.getClass().getSimpleName();
        } finally {
            Binder.restoreCallingIdentity(ident);
        }
    }

    private static volatile long sLastVdResizeSeq = 0;

    private static String vdMoveTask(int taskId, int displayId, int w, int h) {
        if (taskId <= 0 || displayId <= 0 || w <= 0 || h <= 0) {
            return "ERR ARGS";
        }
        long ident = Binder.clearCallingIdentity();
        try {
            Class<?> atmCls = Class.forName("android.app.ActivityTaskManager");
            Object atm = atmCls.getMethod("getService").invoke(null);
            if (atm == null) {
                return "ERR NO_ATM";
            }
            atm.getClass().getMethod("moveRootTaskToDisplay", int.class, int.class)
                    .invoke(atm, taskId, displayId);
            atm.getClass().getMethod("resizeTask", int.class, Rect.class, int.class)
                    .invoke(atm, taskId, new Rect(0, 0, w, h), 0);
            // Guard against Android WM proportional freeform scaling when reparenting from Display 0
            // (e.g. 1920x1080 -> 1280x720 scaling a 1280x720 task down to 853x480 2/3 after finishDrawing):
            // re-assert full target bounds once after layout settles unless a newer resize arrived.
            final long mySeq = ++sLastVdResizeSeq;
            if (sMainHandler != null) {
                sMainHandler.postDelayed(() -> {
                    if (sLastVdResizeSeq != mySeq) {
                        return;
                    }
                    long id2 = Binder.clearCallingIdentity();
                    try {
                        Class<?> c2 = Class.forName("android.app.ActivityTaskManager");
                        Object a2 = c2.getMethod("getService").invoke(null);
                        if (a2 != null) {
                            a2.getClass().getMethod("resizeTask", int.class, Rect.class, int.class)
                                    .invoke(a2, taskId, new Rect(0, 0, w, h), 0);
                        }
                    } catch (Throwable ignored) {
                    } finally {
                        Binder.restoreCallingIdentity(id2);
                    }
                }, 180);
            }
            return "OK VD_MOVE " + taskId + " " + displayId;
        } catch (Throwable t) {
            Log.w(TAG, "VD_MOVE failed task=" + taskId + " disp=" + displayId, t);
            return "ERR VD_MOVE " + t.getClass().getSimpleName();
        } finally {
            Binder.restoreCallingIdentity(ident);
        }
    }

    private static String vdResizeTask(int taskId, int w, int h) {
        if (taskId <= 0 || w <= 0 || h <= 0) {
            return "ERR ARGS";
        }
        ++sLastVdResizeSeq;
        long ident = Binder.clearCallingIdentity();
        try {
            Class<?> atmCls = Class.forName("android.app.ActivityTaskManager");
            Object atm = atmCls.getMethod("getService").invoke(null);
            if (atm == null) {
                return "ERR NO_ATM";
            }
            atm.getClass().getMethod("resizeTask", int.class, Rect.class, int.class)
                    .invoke(atm, taskId, new Rect(0, 0, w, h), 0);
            return "OK VD_RESIZE " + taskId;
        } catch (Throwable t) {
            Log.w(TAG, "VD_RESIZE failed task=" + taskId, t);
            return "ERR VD_RESIZE " + t.getClass().getSimpleName();
        } finally {
            Binder.restoreCallingIdentity(ident);
        }
    }

    private static String vdLaunchOnDisplay(String pkg, int displayId, boolean nativeRelay) {
        if (sContext == null || pkg.isEmpty() || displayId <= 0) {
            return "ERR ARGS";
        }
        ensureDesktopAwake();
        long ident = Binder.clearCallingIdentity();
        try {
            PackageManager pm = sContext.getPackageManager();
            Intent intent = pm.getLaunchIntentForPackage(pkg);
            if (intent == null) {
                return "ERR NO_LAUNCH_INTENT";
            }
            intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_RESET_TASK_IF_NEEDED);
            ActivityOptions opts = ActivityOptions.makeBasic();
            try {
                opts.getClass().getMethod("setLaunchDisplayId", int.class).invoke(opts, displayId);
            } catch (Throwable ignored) {
            }
            try {
                opts.getClass().getMethod("setLaunchWindowingMode", int.class).invoke(opts, 1);
            } catch (Throwable ignored) {
            }
            Bundle bundle = opts.toBundle();
            sContext.startActivity(intent, bundle);
            dismissSwipeKeyguardAfterLaunch(nativeRelay);
            return "OK VD_LAUNCH " + pkg + " " + displayId;
        } catch (Throwable t) {
            Log.w(TAG, "VD_LAUNCH failed pkg=" + pkg + " disp=" + displayId, t);
            return "ERR VD_LAUNCH " + t.getClass().getSimpleName();
        } finally {
            Binder.restoreCallingIdentity(ident);
        }
    }

    private static String vdPulseDisplay(int displayId, int w, int h) {
        if (displayId <= 0 || w <= 248 || h <= 248) {
            return "ERR ARGS";
        }
        long ident = Binder.clearCallingIdentity();
        try {
            Class<?> wmgCls = Class.forName("android.view.WindowManagerGlobal");
            Object wms = wmgCls.getMethod("getWindowManagerService").invoke(null);
            if (wms == null) {
                return "ERR NO_WMS";
            }
            wms.getClass().getMethod("setForcedDisplaySize", int.class, int.class, int.class)
                    .invoke(wms, displayId, w - 2, h - 2);
            try {
                Thread.sleep(250);
            } catch (InterruptedException ie) {
                Thread.currentThread().interrupt();
            }
            wms.getClass().getMethod("clearForcedDisplaySize", int.class)
                    .invoke(wms, displayId);
            return "OK VD_PULSE " + displayId;
        } catch (Throwable t) {
            Log.w(TAG, "VD_PULSE failed disp=" + displayId, t);
            return "ERR VD_PULSE " + t.getClass().getSimpleName();
        } finally {
            Binder.restoreCallingIdentity(ident);
        }
    }

    private static volatile String sPendingThemeHex;
    private static volatile boolean sPendingThemeDark = true;
    private static volatile long sPendingThemeSeq = 0L;

    private static void pushThemeToSystemUiAsync(boolean dark, String hexRgb) {
        sPendingThemeHex = hexRgb;
        sPendingThemeDark = dark;
        final long mySeq = ++sPendingThemeSeq;
        Thread t = new Thread(() -> {
            String cmd = "THEME " + hexRgb + " " + (dark ? "dark" : "light") + "\n";
            // Retry briefly on cold boot while OpenWsaSystemUI binds 127.0.0.1:58532.
            for (int attempt = 0; attempt < 25; attempt++) {
                if (sPendingThemeSeq != mySeq) {
                    return;
                }
                try (Socket s = new Socket()) {
                    s.connect(new java.net.InetSocketAddress("127.0.0.1", 58532), 500);
                    s.setSoTimeout(1000);
                    s.getOutputStream().write(cmd.getBytes(StandardCharsets.UTF_8));
                    s.getOutputStream().flush();
                    BufferedReader br = new BufferedReader(
                            new InputStreamReader(s.getInputStream(), StandardCharsets.UTF_8));
                    String reply = br.readLine();
                    Log.i(TAG, "VD_THEME forwarded to OpenWsaSystemUI:127.0.0.1:58532 -> " + reply);
                    return;
                } catch (Throwable ignored) {
                    try {
                        Thread.sleep(600);
                    } catch (InterruptedException ie) {
                        Thread.currentThread().interrupt();
                        return;
                    }
                }
            }
            Log.w(TAG, "VD_THEME: OpenWsaSystemUI:58532 not reachable after retries");
        }, "WsaThemePush");
        t.setDaemon(true);
        t.start();
    }

    private static String vdApplyTheme(boolean dark, String hexRgb) {
        if (sContext == null || sResolver == null || hexRgb == null || hexRgb.length() != 6) {
            return "ERR ARGS";
        }
        long ident = Binder.clearCallingIdentity();
        try {
            UiModeManager umm = (UiModeManager) sContext.getSystemService(Context.UI_MODE_SERVICE);
            if (umm != null) {
                umm.setNightMode(dark ? UiModeManager.MODE_NIGHT_YES : UiModeManager.MODE_NIGHT_NO);
            }
            String json = "{\"android.theme.customization.color_source\":\"preset\","
                    + "\"android.theme.customization.system_palette\":\"" + hexRgb + "\","
                    + "\"android.theme.customization.accent_color\":\"" + hexRgb + "\","
                    + "\"android.theme.customization.theme_style\":\"VIBRANT\","
                    + "\"_applied_timestamp\":" + System.currentTimeMillis() + "}";
            Settings.Secure.putString(sResolver, "theme_customization_overlay_packages", json);
            // Forward directly to OpenWsaSystemUI (127.0.0.1:58532) so Material You FabricatedOverlay
            // (com.android.systemui:accent & :neutral) updates immediately on cold boot and even when
            // LocalNetworkAccessEnabled=0 blocks host->guest TCP!
            pushThemeToSystemUiAsync(dark, hexRgb);
            return "OK VD_THEME " + (dark ? 1 : 0) + " " + hexRgb;
        } catch (Throwable t) {
            Log.w(TAG, "VD_THEME failed", t);
            return "ERR VD_THEME " + t.getClass().getSimpleName();
        } finally {
            Binder.restoreCallingIdentity(ident);
        }
    }

    private static String vdSetTimeZone(String tzId) {
        if (sContext == null || tzId == null || tzId.isEmpty() || tzId.length() > 64) {
            return "ERR ARGS";
        }
        long ident = Binder.clearCallingIdentity();
        try {
            AlarmManager am = (AlarmManager) sContext.getSystemService(Context.ALARM_SERVICE);
            if (am == null) {
                return "ERR NO_AM";
            }
            am.setTimeZone(tzId);
            return "OK VD_TIMEZONE " + tzId;
        } catch (Throwable t) {
            Log.w(TAG, "VD_TIMEZONE failed tz=" + tzId, t);
            return "ERR VD_TIMEZONE " + t.getClass().getSimpleName();
        } finally {
            Binder.restoreCallingIdentity(ident);
        }
    }

    private static String configureNetwork(String command, boolean nativePort) {
        String[] fields = command.split("\\s+");
        if (fields.length != 4 && fields.length != 5) return "ERR ARGS";
        try {
            int prefix = Integer.parseInt(fields[2]);
            boolean isolated = fields.length == 5 && ("1".equals(fields[4]) || "true".equalsIgnoreCase(fields[4]));
            if (nativePort) {
                if (prefix < 1 || prefix > 32 || (fields.length == 5 && !isolated
                        && !"0".equals(fields[4]) && !"false".equalsIgnoreCase(fields[4]))) return "ERR ARGS";
                InetAddress ip = android.net.InetAddresses.parseNumericAddress(fields[1]);
                InetAddress gateway = android.net.InetAddresses.parseNumericAddress(fields[3]);
                if (!(ip instanceof java.net.Inet4Address) || !(gateway instanceof java.net.Inet4Address)
                        || ip.isAnyLocalAddress() || gateway.isAnyLocalAddress() || ip.isLoopbackAddress()
                        || gateway.isLoopbackAddress() || ip.isMulticastAddress() || gateway.isMulticastAddress()
                        || ip.equals(gateway)) return "ERR ARGS";
                int host = java.nio.ByteBuffer.wrap(ip.getAddress()).getInt();
                int router = java.nio.ByteBuffer.wrap(gateway.getAddress()).getInt();
                int mask = -1 << (32 - prefix);
                if (((host ^ router) & mask) != 0 || (prefix < 31 &&
                        ((host & ~mask) == 0 || (host & ~mask) == ~mask ||
                         (router & ~mask) == 0 || (router & ~mask) == ~mask))) return "ERR ARGS";
            }
            return vdSetNetConfig("eth0", fields[1], prefix, fields[3], isolated, nativePort);
        } catch (IllegalArgumentException e) {
            return "ERR ARGS";
        }
    }

    private static boolean ethernetConfigured(String iface, InetAddress ip, int prefix, InetAddress gateway) {
        ConnectivityManager cm = sContext.getSystemService(ConnectivityManager.class);
        if (cm == null) return false;
        for (Network network : cm.getAllNetworks()) {
            LinkProperties props = cm.getLinkProperties(network);
            if (props != null && iface.equals(props.getInterfaceName()) && !props.getDnsServers().isEmpty()
                    && props.getLinkAddresses().stream().anyMatch(a -> ip.equals(a.getAddress()) && a.getPrefixLength() == prefix)
                    && props.getRoutes().stream().anyMatch(r -> r.isDefaultRoute() && gateway.equals(r.getGateway()))) return true;
        }
        return false;
    }

    private static String vdSetNetConfig(String iface, String guestIp, int prefixLen, String gatewayIp,
                                         boolean isolated, boolean nativePort) {
        if (sContext == null || iface == null || iface.isEmpty()
                || guestIp == null || guestIp.isEmpty()
                || gatewayIp == null || gatewayIp.isEmpty()
                || prefixLen <= 0 || prefixLen > 32) {
            return "ERR ARGS";
        }
        long ident = Binder.clearCallingIdentity();
        try {
            Object em = sContext.getSystemService("ethernet");
            if (em == null) {
                return "ERR NETCFG NO_ETHERNET_MGR";
            }
            InetAddress ipAddr = InetAddress.getByName(guestIp);
            InetAddress gwAddr = InetAddress.getByName(gatewayIp);
            String success = "OK NETCFG " + iface + " " + guestIp + "/" + prefixLen
                    + " gw=" + gatewayIp + " isolated=" + (isolated ? 1 : 0);
            boolean samePolicy = isolated == sLanIsolated && guestIp.equals(sExpectedGuestIp)
                    && iface.equals(sIsolatedIface);
            if (nativePort && samePolicy && ethernetConfigured(iface, ipAddr, prefixLen, gwAddr)) return success;

            // Build LinkAddress(InetAddress, int) or LinkAddress(String)
            Class<?> linkAddrCls = Class.forName("android.net.LinkAddress");
            Object linkAddr;
            try {
                linkAddr = linkAddrCls.getConstructor(InetAddress.class, int.class)
                        .newInstance(ipAddr, prefixLen);
            } catch (NoSuchMethodException e) {
                linkAddr = linkAddrCls.getConstructor(String.class)
                        .newInstance(guestIp + "/" + prefixLen);
            }

            // Use host gateway plus clean global Google DNS (8.8.8.8 / 8.8.4.4) — never China
            // 223.5.5.5 which breaks Google Play/GMS resolution when Private DNS prefers DoT!
            List<InetAddress> dnsList = new ArrayList<>();
            dnsList.add(gwAddr);
            try {
                dnsList.add(InetAddress.getByName("8.8.8.8"));
                dnsList.add(InetAddress.getByName("8.8.4.4"));
            } catch (Throwable ignored) {
            }

            // Build StaticIpConfiguration via Builder (Android 12-15)
            Class<?> sicBuilderCls = Class.forName("android.net.StaticIpConfiguration$Builder");
            Object sicBuilder = sicBuilderCls.getConstructor().newInstance();
            sicBuilderCls.getMethod("setIpAddress", linkAddrCls).invoke(sicBuilder, linkAddr);
            sicBuilderCls.getMethod("setGateway", InetAddress.class).invoke(sicBuilder, gwAddr);
            sicBuilderCls.getMethod("setDnsServers", Iterable.class).invoke(sicBuilder, dnsList);
            Object staticIpConfig = sicBuilderCls.getMethod("build").invoke(sicBuilder);

            // Build IpConfiguration via Builder (Android 12-15)
            Class<?> sicCls = Class.forName("android.net.StaticIpConfiguration");
            Class<?> icBuilderCls = Class.forName("android.net.IpConfiguration$Builder");
            Object icBuilder = icBuilderCls.getConstructor().newInstance();
            icBuilderCls.getMethod("setStaticIpConfiguration", sicCls).invoke(icBuilder, staticIpConfig);
            Object ipConfig = icBuilderCls.getMethod("build").invoke(icBuilder);

            // Apply via EthernetManager.updateConfiguration (Android 13-15) or fallback setConfiguration
            Class<?> icCls = Class.forName("android.net.IpConfiguration");
            boolean applied = false;
            try {
                Class<?> reqBuilderCls = Class.forName("android.net.EthernetNetworkUpdateRequest$Builder");
                Object reqBuilder = reqBuilderCls.getConstructor().newInstance();
                reqBuilderCls.getMethod("setIpConfiguration", icCls).invoke(reqBuilder, ipConfig);
                Object updateReq = reqBuilderCls.getMethod("build").invoke(reqBuilder);

                for (Method m : em.getClass().getMethods()) {
                    if ("updateConfiguration".equals(m.getName()) && m.getParameterTypes().length == 4) {
                        m.invoke(em, iface, updateReq, null, null);
                        applied = true;
                        break;
                    }
                }
            } catch (Throwable t1) {
                Log.w(TAG, "NETCFG updateConfiguration failed, trying setConfiguration", t1);
            }

            if (!applied) {
                em.getClass().getMethod("setConfiguration", String.class, icCls)
                        .invoke(em, iface, ipConfig);
            }

            sLanIsolated = isolated;
            sExpectedGuestIp = guestIp;
            sIsolatedIface = iface;
            if (isolated && (!nativePort || !samePolicy)) {
                // Install kernel LAN-isolation routes in netd for all private LAN subnets
                // (paired with Windows WFP host-side blocking of gateway non-DNS ports) so Android
                // apps cannot reach host LAN IPs or other LAN devices while keeping public internet open.
                ensureLanIsolationCallback();
                Thread fwThread = new Thread(() -> applyLanIsolationRoutes(iface, guestIp), "WsaLanIsolation");
                fwThread.setDaemon(true);
                fwThread.start();
            }

            if (nativePort) {
                // EthernetManager applies the request asynchronously. Allow the host to retry during boot.
                for (int i = 0; i < 5; i++) {
                    if (ethernetConfigured(iface, ipAddr, prefixLen, gwAddr)) return success;
                    SystemClock.sleep(100);
                }
                return "ERR NETCFG PENDING";
            }
            Log.i(TAG, "NETCFG applied static IP " + guestIp + "/" + prefixLen
                    + " gw=" + gatewayIp + " on " + iface + " isolated=" + isolated);
            return success;
        } catch (Throwable t) {
            Throwable cause = (t.getCause() != null) ? t.getCause() : t;
            Log.w(TAG, "NETCFG failed", cause);
            return "ERR NETCFG " + cause.getClass().getSimpleName() + ":" + cause.getMessage();
        } finally {
            Binder.restoreCallingIdentity(ident);
        }
    }

    private static volatile boolean sLanIsolated = false;
    private static volatile boolean sLanCallbackRegistered = false;
    private static volatile String sExpectedGuestIp = "";
    private static volatile String sIsolatedIface = "eth0";
    private static volatile String sLastLanIsoStatus = "none";

    private static void ensureLanIsolationCallback() {
        if (sLanCallbackRegistered) {
            return;
        }
        ConnectivityManager cm = connectivityManager();
        if (cm == null) {
            return;
        }
        try {
            sLanCallbackRegistered = true;
            ConnectivityManager.NetworkCallback cb = new ConnectivityManager.NetworkCallback() {
                @Override
                public void onAvailable(Network network) {
                    if (sLanIsolated && network != null) {
                        BROADCAST.execute(() -> applyLanIsolationForNetwork(network, sIsolatedIface));
                    }
                }

                @Override
                public void onLinkPropertiesChanged(Network network, LinkProperties lp) {
                    if (sLanIsolated && network != null) {
                        BROADCAST.execute(() -> applyLanIsolationForNetwork(network, sIsolatedIface));
                    }
                }
            };
            cm.getClass().getMethod("registerDefaultNetworkCallback", ConnectivityManager.NetworkCallback.class)
                    .invoke(cm, cb);
        } catch (Throwable t) {
            sLanCallbackRegistered = false;
            Log.w(TAG, "LAN isolation callback register failed", t);
        }
    }

    private static void applyLanIsolationForNetwork(Network network, String iface) {
        if (network == null) {
            return;
        }
        int netId = -1;
        try {
            netId = Network.class.getField("netId").getInt(network);
        } catch (Throwable ignored) {
        }
        if (netId <= 0) {
            return;
        }
        applyLanIsolationToNetId(netId, iface);
    }

    private static void applyLanIsolationRoutes(String iface, String expectedGuestIp) {
        long ident = Binder.clearCallingIdentity();
        try {
            ConnectivityManager cm = connectivityManager();
            int netId = -1;
            for (int i = 0; i < 40; i++) {
                if (cm != null) {
                    Network n = cm.getActiveNetwork();
                    if (n != null) {
                        LinkProperties lp = cm.getLinkProperties(n);
                        String lpStr = (lp != null) ? lp.toString() : "";
                        if (expectedGuestIp == null || expectedGuestIp.isEmpty()
                                || lpStr.contains(expectedGuestIp) || i >= 20) {
                            try {
                                int id = Network.class.getField("netId").getInt(n);
                                if (id > 0) {
                                    netId = id;
                                    break;
                                }
                            } catch (Throwable ignored) {
                            }
                        }
                    }
                }
                Thread.sleep(250);
            }
            if (netId <= 0) {
                sLastLanIsoStatus = "no_netId";
                Log.w(TAG, "LAN isolation: no active netId after wait");
                return;
            }
            Thread.sleep(300);
            applyLanIsolationToNetId(netId, iface);
        } catch (Throwable t) {
            Throwable c = (t.getCause() != null) ? t.getCause() : t;
            sLastLanIsoStatus = "ex=" + c.getClass().getSimpleName() + ":" + c.getMessage();
            Log.w(TAG, "LAN isolation error", c);
        } finally {
            Binder.restoreCallingIdentity(ident);
        }
    }

    private static void applyLanIsolationToNetId(int netId, String iface) {
        long ident = Binder.clearCallingIdentity();
        try {
            Class<?> smCls = Class.forName("android.os.ServiceManager");
            Object binder = smCls.getMethod("getService", String.class).invoke(null, "netd");
            if (binder == null) {
                sLastLanIsoStatus = "no_netd_binder";
                return;
            }
            Class<?> stubCls = Class.forName("android.net.INetd$Stub");
            Object netd = stubCls.getMethod("asInterface", Class.forName("android.os.IBinder")).invoke(null, binder);
            Method addRoute = netd.getClass().getMethod(
                    "networkAddRoute", int.class, String.class, String.class, String.class);

            String[] blockedCidrs = new String[] {
                "10.0.0.0/8",
                "172.16.0.0/12",
                "192.168.0.0/16",
                "169.254.0.0/16",
                "100.64.0.0/10"
            };
            int applied = 0;
            String mode = "";
            String lastErr = "";
            for (String cidr : blockedCidrs) {
                // Direct on-link route on eth0 (nextHop="") keeps traffic on the isolated 172.29.0.0/20
                // Hyper-V vSwitch so ARP never resolves for host LAN / RFC1918 targets and packets never
                // reach the NAT gateway (172.29.0.1) or WinNAT, while 0.0.0.0/0 public internet and
                // 172.29.0.0/20 (more specific /20 -> gateway DNS :53) remain 100% intact!
                try {
                    addRoute.invoke(netd, netId, iface, cidr, "");
                    applied++;
                    mode = "onlink";
                } catch (Throwable t1) {
                    try {
                        addRoute.invoke(netd, netId, iface, cidr, "unreachable");
                        applied++;
                        mode = "unreachable";
                    } catch (Throwable t2) {
                        Throwable c = (t2.getCause() != null) ? t2.getCause() : t2;
                        lastErr = c.getClass().getSimpleName() + ":" + c.getMessage();
                        Log.w(TAG, "LAN isolation route failed " + cidr + " netId=" + netId + ": " + lastErr);
                    }
                }
            }
            sLastLanIsoStatus = "netId=" + netId + " mode=" + mode + " applied=" + applied + "/" + blockedCidrs.length
                    + (lastErr.isEmpty() ? "" : " err=" + lastErr);
            Log.i(TAG, "LAN isolation: " + sLastLanIsoStatus);
        } catch (Throwable t) {
            Throwable c = (t.getCause() != null) ? t.getCause() : t;
            sLastLanIsoStatus = "ex=" + c.getClass().getSimpleName() + ":" + c.getMessage();
            Log.w(TAG, "LAN isolation error", c);
        } finally {
            Binder.restoreCallingIdentity(ident);
        }
    }

    /**
     * Android 15 Settings' AbstractEnableAdbPreferenceController has NO ContentObserver on
     * Settings.Global.adb_enabled (it only refreshes in onResume() or via process-local
     * LocalBroadcastManager). When the host flips ADB from OpenWsaSettings while the user has
     * Android's "开发者选项" page open, relaunch ONLY that visible DevelopmentSettingsActivity
     * in-place with preserveWindow=true so the "USB 调试" switch updates immediately without
     * losing scroll position or flashing a new window.
     */
    private static void refreshOpenDevSettingsUi() {
        long ident = Binder.clearCallingIdentity();
        try {
            Class<?> atmCls = Class.forName("android.app.ActivityTaskManager");
            Object atms = atmCls.getMethod("getService").invoke(null);
            if (atms == null) {
                return;
            }
            List<?> tasks = null;
            for (Method m : atms.getClass().getMethods()) {
                if ("getTasks".equals(m.getName())) {
                    Class<?>[] pt = m.getParameterTypes();
                    if (pt.length == 1 && pt[0] == int.class) {
                        tasks = (List<?>) m.invoke(atms, 16);
                        break;
                    }
                }
            }
            if (tasks == null && sContext != null) {
                ActivityManager am = (ActivityManager) sContext.getSystemService(Context.ACTIVITY_SERVICE);
                if (am != null) {
                    tasks = am.getRunningTasks(16);
                }
            }
            if (tasks == null || tasks.isEmpty()) {
                return;
            }
            List<Integer> targetTaskIds = new ArrayList<>();
            for (Object ti : tasks) {
                if (ti == null) continue;
                Object topAct = null;
                try {
                    topAct = ti.getClass().getField("topActivity").get(ti);
                } catch (Throwable ignored) {
                }
                if (topAct == null) continue;
                String flat = topAct.toString();
                // Cover ALL ways Developer Options can be open:
                //   1) External link -> com.android.settings/.Settings$DevelopmentSettingsActivity
                //   2) In-app Settings -> System -> Developer options -> com.android.settings/.SubSettings
                //   3) Maximized two-pane Settings -> com.android.settings/.homepage.SettingsHomepageActivity
                if (flat.contains("com.android.settings")) {
                    int tid = -1;
                    try {
                        tid = ti.getClass().getField("taskId").getInt(ti);
                    } catch (Throwable ignored) {
                        try {
                            tid = ti.getClass().getField("id").getInt(ti);
                        } catch (Throwable ignored2) {
                        }
                    }
                    if (tid > 0 && !targetTaskIds.contains(tid)) {
                        targetTaskIds.add(tid);
                    }
                }
            }
            if (targetTaskIds.isEmpty()) {
                return;
            }

            Object globalLock = null;
            try {
                Method getLock = atms.getClass().getMethod("getGlobalLock");
                getLock.setAccessible(true);
                globalLock = getLock.invoke(atms);
            } catch (Throwable ignored) {
                java.lang.reflect.Field fLock = atms.getClass().getDeclaredField("mGlobalLock");
                fLock.setAccessible(true);
                globalLock = fLock.get(atms);
            }
            java.lang.reflect.Field fRwc = atms.getClass().getDeclaredField("mRootWindowContainer");
            fRwc.setAccessible(true);
            Object rwc = fRwc.get(atms);
            if (globalLock == null || rwc == null) {
                return;
            }
            Method anyTaskForId = rwc.getClass().getDeclaredMethod("anyTaskForId", int.class);
            anyTaskForId.setAccessible(true);

            synchronized (globalLock) {
                for (int tid : targetTaskIds) {
                    Object task = anyTaskForId.invoke(rwc, tid);
                    if (task == null) continue;
                    List<Object> candidates = new ArrayList<>();
                    try {
                        Method getTopVis = task.getClass().getDeclaredMethod("getTopVisibleActivity");
                        getTopVis.setAccessible(true);
                        Object v = getTopVis.invoke(task);
                        if (v != null) candidates.add(v);
                    } catch (Throwable ignored) {
                    }
                    try {
                        Method getTopRes = task.getClass().getDeclaredMethod("getTopResumedActivity");
                        getTopRes.setAccessible(true);
                        Object r = getTopRes.invoke(task);
                        if (r != null && !candidates.contains(r)) candidates.add(r);
                    } catch (Throwable ignored) {
                    }
                    for (Object ar : candidates) {
                        boolean isDevUi = false;
                        String desc = "";
                        try {
                            desc = ar.toString();
                            if (desc.contains("DevelopmentSettings")) {
                                isDevUi = true;
                            }
                        } catch (Throwable ignored) {
                        }
                        if (!isDevUi) {
                            try {
                                java.lang.reflect.Field fIntent = ar.getClass().getDeclaredField("intent");
                                fIntent.setAccessible(true);
                                Object intentObj = fIntent.get(ar);
                                if (intentObj instanceof Intent) {
                                    Intent in = (Intent) intentObj;
                                    String frag = in.getStringExtra(":settings:show_fragment");
                                    String act = in.getAction();
                                    if ((frag != null && frag.contains("DevelopmentSettings"))
                                            || (act != null && act.contains("DEVELOPMENT_SETTINGS"))) {
                                        isDevUi = true;
                                        desc = desc + " frag=" + frag;
                                    }
                                }
                            } catch (Throwable ignored) {
                            }
                        }
                        if (!isDevUi) {
                            continue;
                        }
                        try {
                            Method relaunch = ar.getClass().getDeclaredMethod("relaunchActivityLocked", boolean.class, int.class);
                            relaunch.setAccessible(true);
                            relaunch.invoke(ar, Boolean.TRUE, 0);
                            Log.i(TAG, "Refreshed open DevSettings UI task=" + tid + " (" + desc + ") via relaunchActivityLocked(preserveWindow=true)");
                        } catch (NoSuchMethodException nsme) {
                            Method relaunch1 = ar.getClass().getDeclaredMethod("relaunchActivityLocked", boolean.class);
                            relaunch1.setAccessible(true);
                            relaunch1.invoke(ar, Boolean.TRUE);
                            Log.i(TAG, "Refreshed open DevSettings UI task=" + tid + " (" + desc + ") via relaunchActivityLocked(true)");
                        }
                        break;
                    }
                }
            }
        } catch (Throwable t) {
            Log.w(TAG, "refreshOpenDevSettingsUi failed", t);
        } finally {
            Binder.restoreCallingIdentity(ident);
        }
    }

    private static String openDevSettings() {
        if (sContext == null) {
            return "ERR NO_CONTEXT";
        }
        try {
            Intent intent = new Intent();
            intent.setClassName(
                    "com.android.settings",
                    "com.android.settings.Settings$DevelopmentSettingsDashboardActivity");
            // Bypass Android 13 large-screen DeepLinkHomepageActivity two-pane embedding.
            intent.putExtra(":settings:is_second_layer_page", true);
            intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK);
            sContext.startActivity(intent);
            return "OK DEV_SETTINGS";
        } catch (RuntimeException primaryErr) {
            try {
                Intent fallback = new Intent("android.settings.APPLICATION_DEVELOPMENT_SETTINGS");
                fallback.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
                sContext.startActivity(fallback);
                return "OK DEV_SETTINGS";
            } catch (Throwable t) {
                return "ERR DEV_SETTINGS " + t.getClass().getSimpleName();
            }
        } catch (Throwable t) {
            return "ERR DEV_SETTINGS " + t.getClass().getSimpleName();
        }
    }

    private static final class Client {
        private final java.io.Closeable socket;
        private final boolean nativeRelay;
        private final BufferedReader in;
        private final PrintWriter out;
        private long requestId;
        volatile boolean subscribed;

        Client(Socket socket) throws Exception {
            this(socket, socket.getInputStream(), socket.getOutputStream(), false);
        }

        Client(java.io.Closeable socket, java.io.InputStream input, java.io.OutputStream output,
                boolean nativeRelay) {
            this.socket = socket;
            this.nativeRelay = nativeRelay;
            this.subscribed = nativeRelay;
            this.in = new BufferedReader(new InputStreamReader(input, StandardCharsets.UTF_8));
            this.out = new PrintWriter(new OutputStreamWriter(output, StandardCharsets.UTF_8), true);
        }

        void send(String line) {
            writeLine(requestId, line);
        }

        void sendEvent(String line) {
            writeLine(0, line);
        }

        private synchronized void writeLine(long id, String line) {
            try {
                out.println(nativeRelay ? id + " " + line : line);
                if (nativeRelay && out.checkError()) close();
            } catch (Throwable t) {
                close();
            }
        }

        void close() {
            try {
                socket.close();
            } catch (Throwable ignored) {
            }
            CLIENTS.remove(this);
        }

        void run() {
            try {
                String line;
                while ((line = in.readLine()) != null) {
                    if (nativeRelay) {
                        int split = line.indexOf(' ');
                        if (split < 1 || split > 18 || line.length() > 8192) continue;
                        try {
                            requestId = Long.parseLong(line.substring(0, split));
                        } catch (NumberFormatException invalidId) {
                            continue;
                        }
                        if (requestId <= 0) continue;
                        line = line.substring(split + 1);
                    }
                    String cmd = line.trim();
                    if (cmd.isEmpty()) {
                        continue;
                    }
                    if ("PING".equals(cmd)) {
                        send("PONG");
                    } else if ("GET".equals(cmd)) {
                        send(state());
                    } else if ("SUB".equals(cmd)) {
                        subscribed = true;
                        send("OK SUB");
                        send(state());
                    } else if (nativeRelay && ("TASKS".equals(cmd) || cmd.startsWith("TASK_FOCUS ")
                            || cmd.startsWith("TASK_CLOSE "))) {
                        NativeTasks tasks = sNativeTasks;
                        if (tasks == null) {
                            send("ERR TASK_MONITOR_UNAVAILABLE");
                        } else {
                            try {
                                if ("TASKS".equals(cmd)) {
                                    send("TASKS " + tasks.snapshot());
                                } else {
                                    int taskId = Integer.parseInt(cmd.substring(cmd.indexOf(' ') + 1));
                                    send(tasks.control(taskId, cmd.startsWith("TASK_CLOSE "))
                                            ? "OK " + cmd : "ERR TASK_NOT_FOUND");
                                }
                            } catch (Exception e) {
                                send("ERR TASKS " + e.getClass().getSimpleName());
                            }
                        }
                    } else if ("APPS".equals(cmd)) {
                        send(listAppsJson(true));
                    } else if ("APPS NOICON".equals(cmd)) {
                        send(listAppsJson(false));
                    } else if (cmd.startsWith("STOP ")) {
                        send(forceStopApp(cmd.substring(5).trim()));
                    } else if (cmd.startsWith("SETTINGS ")) {
                        send(openAppSettings(cmd.substring(9).trim()));
                    } else if ("DEV_SETTINGS".equals(cmd)) {
                        send(openDevSettings());
                    } else if (cmd.startsWith("LAUNCH ")) {
                        send(launchApp(cmd.substring(7).trim(), nativeRelay));
                    } else if (cmd.startsWith("VD_FIND ")) {
                        try {
                            send(vdFindDisplay(Integer.parseInt(cmd.substring(8).trim())));
                        } catch (Throwable t) {
                            send("ERR ARGS");
                        }
                    } else if (cmd.startsWith("VD_MOVE ")) {
                        String[] p = cmd.split("\\s+");
                        if (p.length == 5) {
                            try {
                                send(vdMoveTask(Integer.parseInt(p[1]), Integer.parseInt(p[2]),
                                        Integer.parseInt(p[3]), Integer.parseInt(p[4])));
                            } catch (Throwable t) {
                                send("ERR ARGS");
                            }
                        } else {
                            send("ERR ARGS");
                        }
                    } else if (cmd.startsWith("VD_RESIZE ")) {
                        String[] p = cmd.split("\\s+");
                        if (p.length == 4) {
                            try {
                                send(vdResizeTask(Integer.parseInt(p[1]),
                                        Integer.parseInt(p[2]), Integer.parseInt(p[3])));
                            } catch (Throwable t) {
                                send("ERR ARGS");
                            }
                        } else {
                            send("ERR ARGS");
                        }
                    } else if (cmd.startsWith("VD_LAUNCH ")) {
                        String[] p = cmd.split("\\s+");
                        if (p.length == 3) {
                            try {
                                send(vdLaunchOnDisplay(p[1], Integer.parseInt(p[2]), nativeRelay));
                            } catch (Throwable t) {
                                send("ERR ARGS");
                            }
                        } else {
                            send("ERR ARGS");
                        }
                    } else if (cmd.startsWith("VD_PULSE ")) {
                        String[] p = cmd.split("\\s+");
                        if (p.length == 4) {
                            try {
                                send(vdPulseDisplay(Integer.parseInt(p[1]),
                                        Integer.parseInt(p[2]), Integer.parseInt(p[3])));
                            } catch (Throwable t) {
                                send("ERR ARGS");
                            }
                        } else {
                            send("ERR ARGS");
                        }
                    } else if ("QUIT".equals(cmd)) {
                        send("OK BYE");
                        if (!nativeRelay) break;
                    } else if (cmd.startsWith("NETCFG ")) {
                        send(configureNetwork(cmd, nativeRelay));
                    } else if (nativeRelay) {
                        send("ERR CMD");
                    } else if (cmd.startsWith("VD_THEME ")) {
                        String[] p = cmd.split("\\s+");
                        if (p.length == 3) {
                            boolean dk = "1".equals(p[1]) || "dark".equalsIgnoreCase(p[1]) || "true".equalsIgnoreCase(p[1]);
                            send(vdApplyTheme(dk, p[2]));
                        } else {
                            send("ERR ARGS");
                        }
                    } else if (cmd.startsWith("VD_TIMEZONE ")) {
                        send(vdSetTimeZone(cmd.substring(12).trim()));
                    } else if ("LANISO".equals(cmd)) {
                        send("OK LANISO " + sLastLanIsoStatus);
                    } else if ("NETFIX".equals(cmd)) {
                        send(netFix(false));
                    } else if (cmd.startsWith("SET ")) {
                        String[] parts = cmd.split("\\s+");
                        if (parts.length != 3) {
                            send("ERR ARGS");
                            continue;
                        }
                        String key;
                        if ("ADB".equalsIgnoreCase(parts[1])) {
                            key = KEY_ADB;
                        } else if ("DEV".equalsIgnoreCase(parts[1])) {
                            key = KEY_DEV;
                        } else {
                            send("ERR KEY");
                            continue;
                        }
                        int value;
                        if ("1".equals(parts[2]) || "on".equalsIgnoreCase(parts[2])) {
                            value = 1;
                        } else if ("0".equals(parts[2]) || "off".equalsIgnoreCase(parts[2])) {
                            value = 0;
                        } else {
                            send("ERR VALUE");
                            continue;
                        }
                        try {
                            putGlobal(key, value);
                            send("OK " + parts[1].toUpperCase() + "=" + value);
                            BROADCAST.execute(WsaBridge::broadcastState);
                            if (KEY_ADB.equals(key) && sMainHandler != null) {
                                sMainHandler.post(WsaBridge::refreshOpenDevSettingsUi);
                            }
                        } catch (Throwable t) {
                            send("ERR WRITE");
                        }
                    } else {
                        send("ERR CMD");
                    }
                }
            } catch (Throwable ignored) {
            } finally {
                close();
            }
        }
    }
}
