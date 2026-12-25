package org.terminalpp;

import android.content.Intent;
import android.database.Cursor;
import android.net.Uri;
import android.os.Bundle;
import android.provider.OpenableColumns;
import android.util.Log;

import org.qtproject.qt.android.bindings.QtActivity;

import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.util.ArrayList;
import java.util.List;

/**
 * Qt activity for Terminal++ on Android / Android TV.
 *
 * Beyond the stock QtActivity this:
 *   * boots the USB-serial bridge (Qt has no QtSerialPort backend on Android),
 *   * turns ACTION_VIEW / ACTION_SEND intents ("Open with Terminal++") into
 *     real file paths in the app cache so the existing command-line open path
 *     of the desktop app can be reused unchanged, and
 *   * keeps a queue of such files until the native side asks for them, which
 *     removes any ordering dependency on when Qt's main() starts.
 */
public class MainActivity extends QtActivity {

    private static final String TAG = "TerminalPP/Activity";
    private static final List<String> sPendingFiles = new ArrayList<>();

    @Override
    public void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        UsbSerialBridge.init(this);
        if (savedInstanceState == null)
            handleIntent(getIntent());
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        handleIntent(intent);
    }

    /** Called from C++ (AndroidIntentRelay) once the UI is ready. */
    public static String[] takePendingFiles() {
        synchronized (sPendingFiles) {
            String[] out = sPendingFiles.toArray(new String[0]);
            sPendingFiles.clear();
            return out;
        }
    }

    private void handleIntent(Intent intent) {
        if (intent == null)
            return;

        final String action = intent.getAction();
        List<Uri> uris = new ArrayList<>();

        if (Intent.ACTION_VIEW.equals(action)) {
            if (intent.getData() != null)
                uris.add(intent.getData());
        } else if (Intent.ACTION_SEND.equals(action)) {
            Uri stream = intent.getParcelableExtra(Intent.EXTRA_STREAM);
            if (stream != null)
                uris.add(stream);
        } else if (Intent.ACTION_SEND_MULTIPLE.equals(action)) {
            ArrayList<Uri> streams = intent.getParcelableArrayListExtra(Intent.EXTRA_STREAM);
            if (streams != null)
                uris.addAll(streams);
        }

        if (uris.isEmpty())
            return;

        List<String> paths = new ArrayList<>();
        for (Uri uri : uris) {
            String path = materialize(uri);
            if (path != null)
                paths.add(path);
        }
        if (paths.isEmpty())
            return;

        synchronized (sPendingFiles) {
            sPendingFiles.addAll(paths);
        }
        NativeBridge.nativeOnNewIntent();
    }

    /**
     * Copy a content:// URI into the app cache and return a plain filesystem
     * path. The rest of the application (editors, PDF engine, compare tools)
     * works on real paths, so this keeps every existing code path valid.
     */
    private String materialize(Uri uri) {
        if (uri == null)
            return null;

        if ("file".equals(uri.getScheme()))
            return uri.getPath();

        String displayName = "incoming";
        try (Cursor cursor = getContentResolver().query(uri, null, null, null, null)) {
            if (cursor != null && cursor.moveToFirst()) {
                int index = cursor.getColumnIndex(OpenableColumns.DISPLAY_NAME);
                if (index >= 0) {
                    String name = cursor.getString(index);
                    if (name != null && !name.isEmpty())
                        displayName = name;
                }
            }
        } catch (Exception e) {
            Log.w(TAG, "cannot query " + uri + ": " + e);
        }

        File dir = new File(getCacheDir(), "incoming");
        if (!dir.exists() && !dir.mkdirs())
            return null;

        File target = new File(dir, displayName);
        if (target.exists())
            target = new File(dir, System.currentTimeMillis() + "-" + displayName);

        try (InputStream in = getContentResolver().openInputStream(uri);
             FileOutputStream out = new FileOutputStream(target)) {
            if (in == null)
                return null;
            byte[] buffer = new byte[64 * 1024];
            int len;
            while ((len = in.read(buffer)) > 0)
                out.write(buffer, 0, len);
        } catch (Exception e) {
            Log.w(TAG, "cannot copy " + uri + ": " + e);
            return null;
        }
        return target.getAbsolutePath();
    }
}
