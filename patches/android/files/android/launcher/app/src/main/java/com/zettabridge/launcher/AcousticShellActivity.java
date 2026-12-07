package com.zettabridge.launcher;

import android.Manifest;
import android.app.Activity;
import android.app.AlertDialog;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.LinearLayout;
import android.widget.RadioButton;
import android.widget.RadioGroup;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.util.ArrayList;
import java.util.List;

/** The app's only screen: choose the game file once, choose a player, play. */
public class AcousticShellActivity extends Activity {
    private static final String TAG = "AcousticShell";
    private static final String GAME_PKG = "com.astralcell.astralroyale";
    private static final String HELP_URL = "https://github.com/changrun1/acoustic-royale#遊戲檔";
    private static final String UNMUTE_FLAG_NAME = ".game_audio_unmute";   // read by org.fmod.AudioDevice in the game's process
    private static final int REQ_PERMS = 1001, REQ_GAME = 1002;

    private SharedPreferences prefs;
    private TextView hwView, calibView, statusView;
    private RadioButton rbP1, rbP2;
    private CheckBox cbMuteGame;
    private Button btnPlay, btnCalib, btnRestart;
    private float txScale;
    private String busy;   // what is going on, null = nothing
    private final Handler ui = new Handler(Looper.getMainLooper());
    private final Runnable statusPoller = new Runnable() {
        @Override
        public void run() {
            refresh();
            ui.postDelayed(this, 600);
        }
    };

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        prefs = getSharedPreferences("acoustic_royale", MODE_PRIVATE);
        txScale = prefs.getFloat("tx_scale_v3", AcousticEngineService.DEFAULT_TX_SCALE);
        boolean mute = prefs.getBoolean("mute_game_audio", true);
        applyGameMuteFlag(mute);

        ScrollView scroll = new ScrollView(this);
        scroll.setBackgroundColor(Color.parseColor("#0F172A"));
        scroll.setFitsSystemWindows(true);
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(dp(16), dp(16), dp(16), dp(16));
        scroll.addView(root, new ViewGroup.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        TextView title = text("聲音皇室戰爭", 26, "#F8FAFC");
        title.setTypeface(Typeface.DEFAULT_BOLD);
        root.addView(title);
        TextView sub = text("不用網路，兩支手機用喇叭和麥克風對戰", 13, "#94A3B8");
        sub.setPadding(0, dp(4), 0, dp(12));
        root.addView(sub);

        btnPlay = button("", "#15803D");
        btnPlay.setTextSize(TypedValue.COMPLEX_UNIT_SP, 17);
        btnPlay.setPadding(dp(16), dp(15), dp(16), dp(15));
        btnPlay.setOnClickListener(v -> play(false));
        root.addView(btnPlay, cardLp());

        LinearLayout roleCard = card("你是哪一位玩家？（兩個人要選不一樣的）");
        RadioGroup rg = new RadioGroup(this);
        rbP1 = radio("P1 藍方");
        rbP2 = radio("P2 紅方（跟電腦對打時選這個）");
        rg.addView(rbP1);
        rg.addView(rbP2);
        ("p1".equals(prefs.getString("role", "p2")) ? rbP1 : rbP2).setChecked(true);
        rg.setOnCheckedChangeListener((g, id) -> {
            prefs.edit().putString("role", role()).apply();
            refresh();
        });
        roleCard.addView(rg);
        roleCard.addView(text("如果有一邊一直聽不清楚，兩個人互換 P1、P2 試試：兩個角色用的音高不同，而 P1 的比較低，適合高音比較弱的手機。", 12, "#94A3B8"));
        root.addView(roleCard, cardLp());

        LinearLayout soundCard = card("聲音");
        hwView = text("", 13, "#E2E8F0");
        hwView.setLineSpacing(dp(3), 1.0f);
        soundCard.addView(hwView);
        cbMuteGame = new CheckBox(this);
        cbMuteGame.setChecked(mute);
        cbMuteGame.setText("遊戲靜音（最穩。取消的話，遊戲音效會去掉高音，以免蓋住對戰訊號）");
        cbMuteGame.setTextColor(Color.parseColor("#FDE68A"));
        cbMuteGame.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        cbMuteGame.setOnCheckedChangeListener((b, checked) -> {
            prefs.edit().putBoolean("mute_game_audio", checked).apply();
            applyGameMuteFlag(checked);
        });
        soundCard.addView(cbMuteGame);
        calibView = text("對戰中會依對方聽到的狀況自動調整大小聲。", 12, "#38BDF8");
        calibView.setPadding(0, dp(8), 0, dp(8));
        soundCard.addView(calibView);
        btnCalib = button("測試喇叭和麥克風（1 秒）", "#1E40AF");
        btnCalib.setOnClickListener(v -> calibrate());
        soundCard.addView(btnCalib);
        root.addView(soundCard, cardLp());

        LinearLayout stCard = card("狀態");
        statusView = text("", 13, "#A7F3D0");
        statusView.setTypeface(Typeface.MONOSPACE);
        stCard.addView(statusView);
        root.addView(stCard, cardLp());

        btnRestart = button("重新啟動（卡住時用）", "#B45309");
        btnRestart.setOnClickListener(v -> play(true));
        root.addView(btnRestart, cardLp());
        Button stop = button("停止", "#7F1D1D");
        stop.setOnClickListener(v -> {
            startService(new Intent(this, AcousticEngineService.class).setAction(AcousticEngineService.ACTION_STOP));
            ActivePlugin.endGuestProcess(this);
            refresh();
        });
        root.addView(stop, cardLp());

        setContentView(scroll);
        requestMissingPermissions();
    }

    @Override
    protected void onResume() {
        super.onResume();
        ui.post(statusPoller);
    }

    @Override
    protected void onPause() {
        ui.removeCallbacks(statusPoller);
        super.onPause();
    }

    private String role() {
        return rbP1.isChecked() ? "p1" : "p2";
    }

    private boolean engineReady() {
        return AcousticEngineService.isRunning && AcousticEngineService.serverReady && role().equals(AcousticEngineService.activeRole);
    }

    private void refresh() {
        btnPlay.setEnabled(busy == null);
        btnCalib.setEnabled(busy == null);
        btnRestart.setEnabled(busy == null);
        btnPlay.setText(busy != null ? busy
                : PluginStore.find(this, GAME_PKG) == null ? "選擇遊戲檔"
                : engineReady() ? "回到遊戲"
                : "開始（" + role().toUpperCase() + "）");
        hwView.setText(HardwareProbe.inspect(this).toDisplayText());
        statusView.setText(AcousticEngineService.lastStatus + (AcousticEngineService.isRunning
                ? String.format("\n送出 %d｜收到 %d｜清晰度 %.0f dB", AcousticEngineService.txCount, AcousticEngineService.rxCount, AcousticEngineService.lastSnrDb) : ""));
    }

    private void setBusy(String what) {
        ui.post(() -> {
            busy = what;
            refresh();
        });
    }

    private void fail(String what, Throwable t) {
        Log.e(TAG, what, t);
        setBusy(null);
        ui.post(() -> Toast.makeText(this, what + "：" + t.getMessage(), Toast.LENGTH_LONG).show());
    }

    // ------------------------------------------------------------------ play
    private void play(boolean restart) {
        if (busy != null || !microphoneAllowed()) return;
        PluginRecord game = PluginStore.find(this, GAME_PKG);
        if (game == null) {
            askForGame();
            return;
        }
        if (!restart && engineReady()) {
            startActivity(PluginSwitchActivity.intent(this, game.packageName));
            return;
        }
        busy = "正在啟動…";
        refresh();
        AcousticEngineService.serverReady = false;   // before the service starts, so the loop below cannot see the old one
        Intent svc = new Intent(this, AcousticEngineService.class)
                .setAction(AcousticEngineService.ACTION_START)
                .putExtra(AcousticEngineService.EXTRA_ROLE, role())
                .putExtra(AcousticEngineService.EXTRA_TX_SCALE, txScale);
        startForegroundService(svc);
        new Thread(() -> {
            try {
                long deadline = System.currentTimeMillis() + 30_000L;   // the first start also unpacks the server
                while (!AcousticEngineService.serverReady && System.currentTimeMillis() < deadline) Thread.sleep(200);
                if (!AcousticEngineService.serverReady) throw new IOException(AcousticEngineService.lastStatus);
                setBusy(null);
                ui.post(() -> startActivity(PluginSwitchActivity.intent(this, game.packageName)));
            } catch (Throwable t) {
                fail("啟動失敗", t);
            }
        }, "acoustic-launch").start();
    }

    private void askForGame() {
        new AlertDialog.Builder(this)
                .setTitle("需要遊戲檔")
                .setMessage("這個 App 不含遊戲本身。請先下載 AstralRoyale 的 " + GameFile.NAME + "，再到這裡選它。只需要做一次。")
                .setPositiveButton("選擇檔案", (d, w) -> startActivityForResult(
                        new Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*"), REQ_GAME))
                .setNegativeButton("去哪裡下載", (d, w) -> {
                    try {
                        startActivity(new Intent(Intent.ACTION_VIEW, Uri.parse(HELP_URL)));
                    } catch (RuntimeException e) {
                        Toast.makeText(this, HELP_URL, Toast.LENGTH_LONG).show();
                    }
                })
                .show();
    }

    @Override
    protected void onActivityResult(int req, int result, Intent data) {
        super.onActivityResult(req, result, data);
        if (req != REQ_GAME || result != RESULT_OK || data == null || data.getData() == null) return;
        Uri uri = data.getData();
        busy = "正在匯入遊戲，約需一分鐘…";
        refresh();
        new Thread(() -> {
            File original = new File(getCacheDir(), "game-original.apk"), adapted = new File(getCacheDir(), "game-adapted.apk");
            try {
                try (InputStream in = getContentResolver().openInputStream(uri)) {
                    if (in == null) throw new IOException("打不開這個檔案");
                    PluginFiles.copyAtomic(in, original);
                }
                GameFile.adapt(original, adapted);
                original.delete();
                PluginStore.importApkFile(this, adapted);
                setBusy(null);
                ui.post(() -> Toast.makeText(this, "遊戲已就緒，按「開始」就能玩", Toast.LENGTH_LONG).show());
            } catch (Throwable t) {
                fail("匯入失敗", t);
            } finally {
                original.delete();
                adapted.delete();
            }
        }, "acoustic-import").start();
    }

    // ------------------------------------------------------------------ sound
    private void calibrate() {
        if (busy != null || !microphoneAllowed()) return;
        busy = "測試中…";
        refresh();
        int band = rbP1.isChecked() ? AcousticModemJni.BAND_A : AcousticModemJni.BAND_B;
        new Thread(() -> {
            HardwareProbe.CalibrationResult r = HardwareProbe.runCalibration(this, band);
            setBusy(null);
            ui.post(() -> {
                if (r.ok) {
                    txScale = r.recommendedTxScale;
                    prefs.edit().putFloat("tx_scale_v3", txScale).apply();
                    AcousticEngineService.activeTxScale = txScale;
                }
                calibView.setText(r.message);
            });
        }, "acoustic-test").start();
    }

    private void applyGameMuteFlag(boolean mute) {
        File flag = new File(getFilesDir(), UNMUTE_FLAG_NAME);
        if (mute) {
            flag.delete();
            return;
        }
        try (FileOutputStream f = new FileOutputStream(flag)) {
            f.write('1');
        } catch (IOException e) {
            Log.w(TAG, "cannot unmute the game: " + e);
        }
    }

    // ------------------------------------------------------------------ permissions
    private boolean microphoneAllowed() {
        if (checkSelfPermission(Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED) return true;
        requestMissingPermissions();
        Toast.makeText(this, "請先允許使用麥克風", Toast.LENGTH_SHORT).show();
        return false;
    }

    private void requestMissingPermissions() {
        List<String> need = new ArrayList<>();
        need.add(Manifest.permission.RECORD_AUDIO);
        if (Build.VERSION.SDK_INT >= 33) need.add(Manifest.permission.POST_NOTIFICATIONS);
        need.removeIf(p -> checkSelfPermission(p) == PackageManager.PERMISSION_GRANTED);
        if (!need.isEmpty()) requestPermissions(need.toArray(new String[0]), REQ_PERMS);
    }

    // ------------------------------------------------------------------ views
    private TextView text(String s, int sp, String color) {
        TextView t = new TextView(this);
        t.setText(s);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        t.setTextColor(Color.parseColor(color));
        return t;
    }

    private RadioButton radio(String s) {
        RadioButton b = new RadioButton(this);
        b.setId(View.generateViewId());
        b.setText(s);
        b.setTextColor(Color.parseColor("#F1F5F9"));
        b.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
        return b;
    }

    private LinearLayout card(String header) {
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(dp(14), dp(14), dp(14), dp(14));
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(Color.parseColor("#1E293B"));
        bg.setCornerRadius(dp(12));
        bg.setStroke(dp(1), Color.parseColor("#334155"));
        box.setBackground(bg);
        TextView h = text(header, 15, "#38BDF8");
        h.setTypeface(Typeface.DEFAULT_BOLD);
        h.setPadding(0, 0, 0, dp(8));
        box.addView(h);
        return box;
    }

    private Button button(String label, String color) {
        Button b = new Button(this);
        b.setText(label);
        b.setTextColor(Color.WHITE);
        b.setAllCaps(false);
        b.setTypeface(Typeface.DEFAULT_BOLD);
        b.setGravity(Gravity.CENTER);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(Color.parseColor(color));
        bg.setCornerRadius(dp(10));
        b.setBackground(bg);
        b.setPadding(dp(12), dp(12), dp(12), dp(12));
        return b;
    }

    private LinearLayout.LayoutParams cardLp() {
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.bottomMargin = dp(12);
        return lp;
    }

    private int dp(int v) {
        return Math.round(TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics()));
    }
}
