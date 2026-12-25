package org.terminalpp;

/**
 * Single place for every native (C++) entry point the Java layer calls.
 *
 * The methods are registered from JNI_OnLoad() in src/android/androidusbserial.cpp,
 * i.e. the moment libTerminalPP.so is loaded, so they are safe to call from
 * MainActivity.onCreate() onwards.
 */
public final class NativeBridge {

    private NativeBridge() {}

    /** Serial bytes received from a USB adapter (reader thread). */
    public static native void nativeOnData(int handle, byte[] data);

    /** Human readable serial error (reader thread). */
    public static native void nativeOnError(int handle, String text);

    /** The USB adapter went away / was closed from the Java side. */
    public static native void nativeOnClosed(int handle);

    /** A new VIEW / SEND intent delivered files that are now in the cache dir. */
    public static native void nativeOnNewIntent();
}
