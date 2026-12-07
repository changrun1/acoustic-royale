package com.zettabridge.launcher;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.os.Build;
import android.os.IBinder;
import android.system.Os;
import android.util.Log;

import java.io.BufferedInputStream;
import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/**
 * Foreground service with both:
 *   1. the game server on 127.0.0.1:9339 (.NET 9 for Android, its own process)
 *   2. the acoustic modem (modem/android_engine.cpp)
 * They run in the main process, the game in :guest.
 */
public class AcousticEngineService extends Service {
    private static final String TAG = "AcousticEngine";
    private static final String CHANNEL_ID = "acoustic_royale_engine";
    private static final int NOTIF_ID = 19001;

    public static final String ACTION_START = "com.acousticroyale.START";
    public static final String ACTION_STOP = "com.acousticroyale.STOP";
    public static final String EXTRA_ROLE = "role";         // "p1" or "p2"
    public static final String EXTRA_TX_SCALE = "tx_scale";
    static final float DEFAULT_TX_SCALE = 0.095f;

    private static final int UDP_SERVER_TX_PORT = 19001;      // Server sends -> Service listens here -> Speaker
    private static final int UDP_SERVER_RX_PORT = 19002;      // Mic decodes -> Service sends here -> Server listens

    // Live shared telemetry for Shell UI
    public static volatile boolean isRunning = false;
    public static volatile boolean serverReady = false;
    public static volatile String activeRole = "p2";
    public static volatile float activeTxScale = DEFAULT_TX_SCALE;
    public static volatile int txCount = 0;
    public static volatile int rxCount = 0;
    public static volatile int syncCount = 0;
    public static volatile float lastSnrDb = 0f;
    public static volatile String lastStatus = "待命中";
    public static volatile String lastServerLog = "";

    private final AtomicBoolean running = new AtomicBoolean(false);
    private Process serverProc;

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        String action = intent != null ? intent.getAction() : ACTION_START;
        if (ACTION_STOP.equals(action)) {
            stopEngine();
            stopForeground(STOP_FOREGROUND_REMOVE);
            stopSelf();
            return START_NOT_STICKY;
        }

        String role = intent != null && intent.getStringExtra(EXTRA_ROLE) != null
                ? intent.getStringExtra(EXTRA_ROLE) : "p2";
        float txScale = intent != null ? intent.getFloatExtra(EXTRA_TX_SCALE, DEFAULT_TX_SCALE) : DEFAULT_TX_SCALE;

        startAsForeground(role);
        if (running.get()) {
            // Restart cleanly if role or scale changed
            stopEngine();
        }
        startEngine(role, txScale);
        return START_NOT_STICKY;   // Android does not let a service take the microphone again by itself
    }

    @Override
    public void onDestroy() {
        stopEngine();
        super.onDestroy();
    }

    private void startAsForeground(String role) {
        NotificationManager nm = (NotificationManager) getSystemService(Context.NOTIFICATION_SERVICE);
        if (nm != null && Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            NotificationChannel ch = new NotificationChannel(CHANNEL_ID, "對戰中", NotificationManager.IMPORTANCE_LOW);
            ch.setSound(null, null);
            nm.createNotificationChannel(ch);
        }
        Intent open = new Intent(this, AcousticShellActivity.class);
        PendingIntent pi = PendingIntent.getActivity(this, 0, open, PendingIntent.FLAG_IMMUTABLE);
        Notification.Builder nb = Build.VERSION.SDK_INT >= Build.VERSION_CODES.O
                ? new Notification.Builder(this, CHANNEL_ID)
                : new Notification.Builder(this);
        Notification notif = nb
                .setContentTitle("聲音皇室戰爭運作中（" + role.toUpperCase() + "）")
                .setContentText("正在用喇叭和麥克風連線")
                .setSmallIcon(android.R.drawable.ic_btn_speak_now)
                .setContentIntent(pi)
                .setOngoing(true)
                .build();

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            startForeground(NOTIF_ID, notif,
                    ServiceInfo.FOREGROUND_SERVICE_TYPE_MICROPHONE | ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PLAYBACK);
        } else {
            startForeground(NOTIF_ID, notif);
        }
    }

    private void startEngine(String role, float txScale) {
        running.set(true);
        isRunning = true;
        serverReady = false;
        activeRole = role;
        activeTxScale = txScale;
        txCount = 0;
        rxCount = 0;
        syncCount = 0;
        lastSnrDb = 0f;
        lastStatus = "正在啟動…";

        new Thread(() -> {
            try {
                File srvDir = ensureServerExtracted();
                if (!new File(srvDir, "GameAssets/csv_logic").isDirectory()) {
                    GameFile.extractTables(PluginStore.find(this, "com.astralcell.astralroyale").apk(), srvDir);
                }
                startLocalServer(srvDir, role);
                startModem(role, txScale);
            } catch (Throwable t) {
                Log.e(TAG, "Engine start failed", t);
                lastStatus = "引擎啟動失敗：" + t.getMessage();
                stopEngine();
            }
        }, "acoustic-bootstrap").start();
    }

    private void stopEngine() {
        running.set(false);
        isRunning = false;
        serverReady = false;
        AcousticModemJni.nativeStop();
        if (serverProc != null) { try { serverProc.destroyForcibly(); } catch (Throwable ignored) {} serverProc = null; }
        lastStatus = "引擎已停止";
    }

    private File ensureServerExtracted() throws IOException {
        File srvDir = new File(getFilesDir(), "server");
        File marker = new File(srvDir, ".extracted");
        String version;   // changes with every bundle, so an app update also updates the server
        try (InputStream in = getAssets().open("server/version.txt")) {
            byte[] v = new byte[64];
            version = new String(v, 0, Math.max(0, in.read(v)), StandardCharsets.UTF_8).trim();
        }
        String nativeDir = getApplicationInfo().nativeLibraryDir;

        String have = "";
        if (marker.isFile()) {
            try (BufferedReader br = new BufferedReader(new InputStreamReader(new FileInputStream(marker), StandardCharsets.UTF_8))) {
                have = String.valueOf(br.readLine());
            }
        }
        if (!have.equals(version) || !new File(srvDir, "ClashRoyale.dll").isFile()) {
            lastStatus = "第一次啟動，正在解壓縮…";
            PluginFiles.deleteRecursive(srvDir);
            if (!srvDir.mkdirs()) throw new IOException("cannot mkdir " + srvDir);
            try (InputStream raw = getAssets().open("server/server_bundle.zip");
                 ZipInputStream zis = new ZipInputStream(new BufferedInputStream(raw, 65536))) {
                byte[] buf = new byte[65536];
                ZipEntry ze;
                while ((ze = zis.getNextEntry()) != null) {
                    if (ze.isDirectory()) continue;
                    File out = new File(srvDir, ze.getName());
                    File parent = out.getParentFile();
                    if (parent != null && !parent.isDirectory()) parent.mkdirs();
                    try (FileOutputStream fos = new FileOutputStream(out)) {
                        int n;
                        while ((n = zis.read(buf)) > 0) fos.write(buf, 0, n);
                    }
                }
            }
            try (FileOutputStream fos = new FileOutputStream(marker)) {
                fos.write(version.getBytes(StandardCharsets.UTF_8));
            }
        }

        // Always refresh symlinks to nativeLibraryDir (path can change after app reinstall/update!)
        String[] dotnetSos = new String[] {
                "libcoreclr.so",
                "libhostfxr.so",
                "libhostpolicy.so",
                "libSystem.Globalization.Native.so",
                "libSystem.IO.Compression.Native.so",
                "libSystem.Native.so",
                "libSystem.Security.Cryptography.Native.OpenSsl.so"
        };
        for (String so : dotnetSos) {
            File link = new File(srvDir, so);
            try { Os.remove(link.getAbsolutePath()); } catch (Throwable ignored) {}
            try {
                Os.symlink(new File(nativeDir, so).getAbsolutePath(), link.getAbsolutePath());
            } catch (Exception e) {
                throw new IOException("symlink failed for " + so + ": " + e.getMessage(), e);
            }
        }
        return srvDir;
    }

    private void startLocalServer(File srvDir, String role) throws IOException {
        String nativeDir = getApplicationInfo().nativeLibraryDir;
        File launcher = new File(nativeDir, "libcrserver.so");
        File dll = new File(srvDir, "ClashRoyale.dll");

        ProcessBuilder pb = new ProcessBuilder(
                launcher.getAbsolutePath(),
                nativeDir,
                dll.getAbsolutePath(),
                "--role", role.toLowerCase(),
                "--port", "9339",
                "--bridge-tx", "127.0.0.1:" + UDP_SERVER_TX_PORT,
                "--bridge-rx", String.valueOf(UDP_SERVER_RX_PORT),
                "--trace"
        );
        pb.directory(srvDir);
        pb.redirectErrorStream(true);
        pb.environment().put("LD_LIBRARY_PATH", nativeDir);
        pb.environment().put("DOTNET_SYSTEM_GLOBALIZATION_INVARIANT", "1");
        pb.environment().put("HOME", srvDir.getAbsolutePath());
        pb.environment().put("TMPDIR", getCacheDir().getAbsolutePath());

        serverProc = pb.start();
        Log.i(TAG, "Spawned local ClashRoyale server role=" + role);
        new Thread(() -> {
            try (BufferedReader br = new BufferedReader(new InputStreamReader(serverProc.getInputStream(), StandardCharsets.UTF_8))) {
                String line;
                while ((line = br.readLine()) != null) {
                    Log.i("CR-Server", line);
                    lastServerLog = line;
                    if (line.contains("Listening on") || line.contains("Let's play ClashRoyale")) {
                        serverReady = true;
                        lastStatus = "已就緒（" + role.toUpperCase() + "），兩邊都按「對戰」就會開始";
                    }
                }
            } catch (Throwable ignored) {}
            if (running.get()) {
                serverReady = false;
                lastStatus = "⚠ 伺服器停止了：" + lastServerLog;
            }
        }, "cr-server-log").start();
    }

    /** The native engine does the work; this only copies its counters for the UI. */
    private void startModem(String role, float txScale) throws IOException {
        if (!AcousticModemJni.nativeStart("p1".equalsIgnoreCase(role) ? 1 : 2, txScale, UDP_SERVER_TX_PORT, UDP_SERVER_RX_PORT)) {
            throw new IOException("無法開啟喇叭或麥克風");
        }
        new Thread(() -> {
            float gain = txScale;
            int seen = -1;
            while (running.get()) {
                try { Thread.sleep(250); } catch (InterruptedException e) { break; }
                if (activeTxScale != gain) AcousticModemJni.nativeSetGain(gain = activeTxScale);
                float[] s = AcousticModemJni.nativeStats();
                if (s == null) break;
                txCount = (int) s[0];
                rxCount = (int) s[1];
                syncCount = (int) s[2];
                lastSnrDb = s[3];
                if (txCount + rxCount != seen && txCount + rxCount > 0) {
                    int type = (int) s[4];
                    lastStatus = String.format("%s %s｜SNR %.0f dB｜喇叭延遲 %.0f ms｜音訊中斷 %d", type < 0 ? "送出" : "收到",
                            AcousticModemJni.typeName(Math.abs(type)), s[3], s[9], (int) (s[5] + s[6]));
                }
                seen = txCount + rxCount;
                if (s[10] == 0f) lastStatus = "⚠ 麥克風完全沒有聲音：請檢查系統的麥克風隱私開關";
            }
        }, "acoustic-stats").start();
    }
}
