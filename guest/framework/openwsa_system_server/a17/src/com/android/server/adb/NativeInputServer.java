package com.android.server.adb;

import android.content.Context;
import android.os.ParcelFileDescriptor;
import android.os.SystemClock;
import android.util.Log;
import com.android.systemui.openwsa.OpenWsaInputHandler;
import com.android.systemui.openwsa.OpenWsaProto;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.EOFException;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;

/** Reads the existing UserInput messages from the VM's dedicated virtio serial port. */
public final class NativeInputServer {
    private final OpenWsaInputHandler handler;

    public NativeInputServer(Context context) {
        handler = new OpenWsaInputHandler(context, WsaBridge::displayForVisibleTask);
    }

    public void start() {
        Thread thread = new Thread(this::listen, "OpenWsaUserInput");
        thread.setDaemon(true);
        thread.start();
    }

    private void listen() {
        while (true) {
            try (ParcelFileDescriptor port = WsaBridge.openNativePort("/dev/vport0p2")) {
                process(port);
            } catch (EOFException disconnected) {
                // DisplayHost can reconnect to the port after a restart.
            } catch (Exception error) {
                Log.w("OpenWsaUserInput", "Unable to open input socket", error);
            }
            SystemClock.sleep(1000);
        }
    }

    private void process(ParcelFileDescriptor port) throws IOException {
        DataInputStream in = new DataInputStream(new java.io.BufferedInputStream(new FileInputStream(port.getFileDescriptor())));
        DataOutputStream out = new DataOutputStream(new java.io.BufferedOutputStream(new FileOutputStream(port.getFileDescriptor())));
        handler.refreshDisplayMap();
        while (true) {
            int size = Integer.reverseBytes(in.readInt());
            if (size <= 0 || size > 65536) throw new IOException("Invalid input frame size");
            byte[] frame = new byte[size];
            in.readFully(frame);
            OpenWsaProto.ApiMsg message = OpenWsaProto.parseApiMessage(frame);
            byte[] payload = handler.handleUserInput(message);
            if (payload == null) continue;
            byte[] reply = OpenWsaProto.buildApiReply(message.callId, 0, payload);
            out.writeInt(Integer.reverseBytes(reply.length));
            out.write(reply);
            out.flush();
        }
    }
}
