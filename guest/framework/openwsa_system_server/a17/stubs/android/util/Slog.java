package android.util;

public class Slog {
    public static native int i(String tag, String msg);
    public static native int w(String tag, String msg);
    public static native int w(String tag, String msg, Throwable error);
    public static native int e(String tag, String msg);
    public static native int e(String tag, String msg, Throwable error);
}
