package com.android.systemui.openwsa;

import android.util.Slog;
import java.util.concurrent.atomic.AtomicLong;

/**
 * Clean-room open-source AF_VSOCK channel client for OpenWSA (zero librcm.so).
 */
public final class OpenWsaVsockChannel {
    private static final String TAG = "OpenWsaVsock";
    private static final AtomicLong sNextCallId = new AtomicLong(1);
    private static volatile boolean sLibLoaded;

    static {
        try {
            System.loadLibrary("openwsa_vsock");
            sLibLoaded = true;
        } catch (Throwable t) {
            Slog.e(TAG, "Failed to load libopenwsa_vsock.so", t);
        }
    }

    public interface MessageListener {
        void onMessage(OpenWsaVsockChannel ch, OpenWsaProto.ApiMsg msg);
        default void onConnected(OpenWsaVsockChannel ch) {}
    }

    private final String mName;
    private final MessageListener mListener;
    private final Object mWriteLock = new Object();
    private volatile int mFd = -1;
    private volatile boolean mStopped;
    private Thread mThread;

    public OpenWsaVsockChannel(String name, MessageListener listener) {
        mName = name;
        mListener = listener;
    }

    public synchronized void start() {
        if (!sLibLoaded) {
            Slog.e(TAG, "Cannot start channel '" + mName + "': native library not loaded");
            return;
        }
        if (mThread != null && mThread.isAlive()) return;
        mStopped = false;
        mThread = new Thread(this::runLoop, "OpenWsaCh-" + mName);
        mThread.setDaemon(true);
        mThread.start();
    }

    public void stop() {
        synchronized (mWriteLock) {
            mStopped = true;
            // Wake the reader; only its owning thread closes the descriptor.
            if (mFd >= 0) nativeShutdown(mFd);
        }
    }

    public boolean isConnected() {
        return mFd >= 0;
    }

    public long sendCall(byte[] payload) {
        int fd = mFd;
        if (fd < 0) return -1;
        long cid = sNextCallId.getAndIncrement();
        byte[] frame = OpenWsaProto.buildApiCall(cid, payload);
        synchronized (mWriteLock) {
            if (mFd != fd || fd < 0) return -1;
            return nativeWriteFrame(fd, frame) ? cid : -1;
        }
    }

    public boolean sendReply(long callId, int retCode, byte[] payload) {
        int fd = mFd;
        if (fd < 0) return false;
        byte[] frame = OpenWsaProto.buildApiReply(callId, retCode, payload);
        synchronized (mWriteLock) {
            if (mFd != fd || fd < 0) return false;
            return nativeWriteFrame(fd, frame);
        }
    }

    private void runLoop() {
        while (!mStopped) {
            int fd = nativeOpenChannel(mName);
            if (fd < 0) {
                try { Thread.sleep(1000); } catch (InterruptedException ignored) {}
                continue;
            }
            synchronized (mWriteLock) {
                if (mStopped) {
                    nativeClose(fd);
                    return;
                }
                mFd = fd;
            }
            Slog.i(TAG, "Channel '" + mName + "' connected (fd=" + fd + ")");
            if (mListener != null) {
                try { mListener.onConnected(this); } catch (Throwable t) { Slog.w(TAG, mName + " onConnected err", t); }
            }
            while (!mStopped) {
                byte[] frame = nativeReadFrame(fd);
                if (frame == null) break;
                try {
                    OpenWsaProto.ApiMsg msg = OpenWsaProto.parseApiMessage(frame);
                    if (mListener != null) {
                        mListener.onMessage(this, msg);
                    }
                } catch (Throwable t) {
                    Slog.w(TAG, mName + " dispatch err", t);
                }
            }
            synchronized (mWriteLock) {
                mFd = -1;
                nativeClose(fd);
            }
            Slog.w(TAG, "Channel '" + mName + "' disconnected, reconnecting...");
            if (!mStopped) {
                try { Thread.sleep(500); } catch (InterruptedException ignored) {}
            }
        }
    }

    private static native int nativeOpenChannel(String name);
    private static native byte[] nativeReadFrame(int fd);
    private static native boolean nativeWriteFrame(int fd, byte[] data);
    private static native void nativeShutdown(int fd);
    private static native void nativeClose(int fd);
}
