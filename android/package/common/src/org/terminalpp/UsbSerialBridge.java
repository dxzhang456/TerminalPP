package org.terminalpp;

import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.hardware.usb.UsbDevice;
import android.hardware.usb.UsbDeviceConnection;
import android.hardware.usb.UsbManager;
import android.os.Build;
import android.util.Log;

import com.hoho.android.usbserial.driver.UsbSerialDriver;
import com.hoho.android.usbserial.driver.UsbSerialPort;
import com.hoho.android.usbserial.driver.UsbSerialProber;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.IOException;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

/**
 * Turns Android's USB-Host API into the byte-stream interface the native
 * SerialSession expects.
 *
 * Qt for Android ships no QtSerialPort backend, so the UART feature of the
 * desktop app is provided here: USB adapters are enumerated, the OS permission
 * is requested per device, and the actual chip protocol (CDC-ACM, FTDI,
 * CH340/CH341, CP210x, PL2303, ...) is handled by the bundled
 * usb-serial-for-android library. Reads are delivered to C++ through
 * NativeBridge.nativeOnData().
 *
 * Port names use the "<deviceId>:<portIndex>" form, which is opaque to the
 * native side and stable for the lifetime of a plugged-in adapter.
 */
public final class UsbSerialBridge {

    private static final String TAG = "TerminalPP/USB";
    public static final String ACTION_USB_PERMISSION = "org.terminalpp.USB_PERMISSION";

    private static final class Handle {
        UsbSerialPort port;
        Thread reader;
        volatile boolean running;
    }

    private static final Map<Integer, Handle> sHandles = new HashMap<>();
    private static UsbManager sManager;
    private static BroadcastReceiver sReceiver;

    private UsbSerialBridge() {}

    // -----------------------------------------------------------------------
    // Initialisation (called from MainActivity.onCreate)
    // -----------------------------------------------------------------------
    public static synchronized void init(Context context) {
        if (sManager != null)
            return;
        sManager = (UsbManager) context.getApplicationContext()
                .getSystemService(Context.USB_SERVICE);

        sReceiver = new BroadcastReceiver() {
            @Override
            public void onReceive(Context ctx, Intent intent) {
                final String action = intent.getAction();
                if (ACTION_USB_PERMISSION.equals(action)) {
                    // The next listPorts()/open() attempt sees the granted state.
                    NativeBridge.nativeOnNewIntent();
                } else if (UsbManager.ACTION_USB_DEVICE_ATTACHED.equals(action)) {
                    NativeBridge.nativeOnNewIntent();
                } else if (UsbManager.ACTION_USB_DEVICE_DETACHED.equals(action)) {
                    UsbDevice device = intent.getParcelableExtra(UsbManager.EXTRA_DEVICE);
                    if (device != null)
                        closeHandlesFor(device.getDeviceId());
                }
            }
        };

        IntentFilter filter = new IntentFilter();
        filter.addAction(ACTION_USB_PERMISSION);
        filter.addAction(UsbManager.ACTION_USB_DEVICE_ATTACHED);
        filter.addAction(UsbManager.ACTION_USB_DEVICE_DETACHED);
        if (Build.VERSION.SDK_INT >= 33)
            context.registerReceiver(sReceiver, filter, Context.RECEIVER_NOT_EXPORTED);
        else
            context.registerReceiver(sReceiver, filter);
    }

    // -----------------------------------------------------------------------
    // Enumeration
    // -----------------------------------------------------------------------
    public static String listPorts(Context context) {
        JSONArray array = new JSONArray();
        if (sManager == null)
            init(context);
        if (sManager == null)
            return array.toString();

        try {
            for (UsbSerialDriver driver : UsbSerialProber.getDefaultProber().findAllDrivers(sManager)) {
                UsbDevice device = driver.getDevice();
                for (UsbSerialPort port : driver.getPorts()) {
                    JSONObject entry = new JSONObject();
                    entry.put("port", device.getDeviceId() + ":" + port.getPortNumber());
                    entry.put("chip", driver.getClass().getSimpleName().replace("SerialDriver", ""));
                    entry.put("vendor", device.getVendorId());
                    entry.put("product", device.getProductId());
                    entry.put("granted", sManager.hasPermission(device));
                    String product = device.getProductName();
                    entry.put("description", product == null ? device.getDeviceName() : product);
                    array.put(entry);
                }
            }
        } catch (Exception e) {
            Log.w(TAG, "listPorts failed: " + e);
        }
        return array.toString();
    }

    /** Ask the OS to grant access to the adapter behind {@code portName}. */
    public static void requestPermission(Context context, String portName) {
        if (sManager == null)
            init(context);
        UsbSerialPort port = findPort(portName);
        if (sManager == null || port == null)
            return;
        UsbDevice device = port.getDevice();
        if (sManager.hasPermission(device))
            return;

        int flags = PendingIntent.FLAG_UPDATE_CURRENT;
        if (Build.VERSION.SDK_INT >= 31)
            flags |= PendingIntent.FLAG_MUTABLE;
        PendingIntent pi = PendingIntent.getBroadcast(
                context.getApplicationContext(), 0,
                new Intent(ACTION_USB_PERMISSION).setPackage(context.getPackageName()),
                flags);
        sManager.requestPermission(device, pi);
    }

    // -----------------------------------------------------------------------
    // Open / write / close
    // -----------------------------------------------------------------------
    public static boolean open(int handleId, Context context, String portName,
                               int baudRate, int dataBits, int parity,
                               int stopBits, int flow) {
        if (sManager == null)
            init(context);
        if (sManager == null)
            return false;

        UsbSerialPort port = findPort(portName);
        if (port == null) {
            NativeBridge.nativeOnError(handleId, "USB serial device " + portName + " not found");
            return false;
        }

        UsbDevice device = port.getDevice();
        if (!sManager.hasPermission(device)) {
            requestPermission(context, portName);
            NativeBridge.nativeOnError(handleId,
                    "USB permission required for " + portName
                            + ". Allow it, then open the session again.");
            return false;
        }

        try {
            UsbDeviceConnection connection = sManager.openDevice(device);
            if (connection == null) {
                NativeBridge.nativeOnError(handleId, "Cannot open USB device " + portName);
                return false;
            }
            port.open(connection);
            port.setParameters(baudRate, toDataBits(dataBits), toStopBits(stopBits),
                    toParity(parity));
            port.setFlowControl(toFlowControl(flow));
            try {
                port.setDTR(true);
                port.setRTS(true);
            } catch (IOException ignored) {
                // Not every chip exposes modem lines; harmless.
            }
        } catch (Exception e) {
            NativeBridge.nativeOnError(handleId, "Cannot configure " + portName + ": " + e.getMessage());
            return false;
        }

        final Handle handle = new Handle();
        handle.port = port;
        handle.running = true;

        synchronized (sHandles) {
            sHandles.put(handleId, handle);
        }

        handle.reader = new Thread(new Runnable() {
            @Override
            public void run() {
                readerLoop(handleId, handle);
            }
        }, "usbserial-reader-" + handleId);
        handle.reader.start();
        return true;
    }

    public static boolean write(int handleId, byte[] data) {
        Handle handle;
        synchronized (sHandles) {
            handle = sHandles.get(handleId);
        }
        if (handle == null || !handle.running)
            return false;
        try {
            handle.port.write(data, 2000);
            return true;
        } catch (Exception e) {
            NativeBridge.nativeOnError(handleId, "USB write failed: " + e.getMessage());
            return false;
        }
    }

    public static void close(int handleId) {
        Handle handle;
        synchronized (sHandles) {
            handle = sHandles.remove(handleId);
        }
        if (handle == null)
            return;
        handle.running = false;
        try {
            handle.port.close();
        } catch (Exception ignored) {
        }
        if (handle.reader != null)
            handle.reader.interrupt();
    }

    // -----------------------------------------------------------------------
    // Internals
    // -----------------------------------------------------------------------
    private static void readerLoop(int handleId, Handle handle) {
        byte[] buffer = new byte[8192];
        while (handle.running) {
            try {
                int len = handle.port.read(buffer, 200);
                if (len > 0) {
                    byte[] chunk = new byte[len];
                    System.arraycopy(buffer, 0, chunk, 0, len);
                    NativeBridge.nativeOnData(handleId, chunk);
                }
            } catch (Exception e) {
                if (handle.running)
                    NativeBridge.nativeOnError(handleId, "USB read failed: " + e.getMessage());
                break;
            }
        }
        boolean wasRunning = handle.running;
        handle.running = false;
        synchronized (sHandles) {
            sHandles.remove(handleId);
        }
        if (wasRunning)
            NativeBridge.nativeOnClosed(handleId);
    }

    private static void closeHandlesFor(int deviceId) {
        List<Integer> ids = new ArrayList<>();
        synchronized (sHandles) {
            for (Map.Entry<Integer, Handle> entry : sHandles.entrySet()) {
                UsbSerialPort port = entry.getValue().port;
                if (port != null && port.getDevice().getDeviceId() == deviceId)
                    ids.add(entry.getKey());
            }
        }
        for (Integer id : ids) {
            NativeBridge.nativeOnClosed(id);
            close(id);
        }
    }

    private static UsbSerialPort findPort(String portName) {
        if (sManager == null || portName == null)
            return null;
        final String[] parts = portName.split(":");
        if (parts.length != 2)
            return null;
        int deviceId;
        int portIndex;
        try {
            deviceId = Integer.parseInt(parts[0]);
            portIndex = Integer.parseInt(parts[1]);
        } catch (NumberFormatException e) {
            return null;
        }
        for (UsbSerialDriver driver : UsbSerialProber.getDefaultProber().findAllDrivers(sManager)) {
            if (driver.getDevice().getDeviceId() != deviceId)
                continue;
            for (UsbSerialPort port : driver.getPorts())
                if (port.getPortNumber() == portIndex)
                    return port;
        }
        return null;
    }

    // Native enums (src/terminal/serialtypes.h) -> library constants.
    private static int toDataBits(int dataBits) {
        switch (dataBits) {
            case 5: return UsbSerialPort.DATABITS_5;
            case 6: return UsbSerialPort.DATABITS_6;
            case 7: return UsbSerialPort.DATABITS_7;
            default: return UsbSerialPort.DATABITS_8;
        }
    }

    private static int toParity(int parity) {
        switch (parity) {
            case 2: return UsbSerialPort.PARITY_EVEN;
            case 3: return UsbSerialPort.PARITY_ODD;
            case 4: return UsbSerialPort.PARITY_SPACE;
            case 5: return UsbSerialPort.PARITY_MARK;
            default: return UsbSerialPort.PARITY_NONE;
        }
    }

    private static int toStopBits(int stopBits) {
        switch (stopBits) {
            case 2: return UsbSerialPort.STOPBITS_2;
            case 3: return UsbSerialPort.STOPBITS_1_5;
            default: return UsbSerialPort.STOPBITS_1;
        }
    }

    private static UsbSerialPort.FlowControl toFlowControl(int flow) {
        switch (flow) {
            case 1: return UsbSerialPort.FlowControl.RTS_CTS;
            case 2: return UsbSerialPort.FlowControl.XON_XOFF;
            default: return UsbSerialPort.FlowControl.NONE;
        }
    }
}
