package com.zettabridge.launcher;

import android.Manifest;
import android.content.Context;
import android.content.pm.PackageManager;
import android.media.AudioAttributes;
import android.media.AudioDeviceInfo;
import android.media.AudioFormat;
import android.media.AudioManager;
import android.media.AudioRecord;
import android.media.AudioTrack;
import android.media.MediaRecorder;
import android.os.Build;

/**
 * What the player should know about this phone's sound, and a one-second test of speaker and microphone.
 */
public final class HardwareProbe {

    public static final class Report {
        public String model;
        public boolean headphonesConnected;
        public String headphoneName;
        public int mediaVolume;
        public int maxMediaVolume = 1;

        public String toDisplayText() {
            int percent = Math.round(100f * mediaVolume / maxMediaVolume);
            String volume = "媒體音量 " + percent + "%"
                    + (percent == 0 ? " ⚠ 靜音時無法對戰" : percent < 25 ? " ⚠ 偏小，建議 30–50%" : percent > 70 ? " ⚠ 偏大，建議 30–50%" : " ✓");
            return model + "\n" + volume + (headphonesConnected ? "\n⚠ 接著耳機（" + headphoneName + "），請拔掉或中斷連線" : "");
        }
    }

    public static final class CalibrationResult {
        public boolean ok;
        public String message;
        public float noiseRms;
        public float selfBleedPeak;
        public float recommendedTxScale;
        public boolean loopbackDecoded;
        public float loopbackSnrDb;
    }

    public static Report inspect(Context ctx) {
        Report r = new Report();
        r.model = Build.MANUFACTURER + " " + Build.MODEL + "（Android " + Build.VERSION.RELEASE + "）";
        AudioManager am = (AudioManager) ctx.getSystemService(Context.AUDIO_SERVICE);
        if (am != null) {
            r.mediaVolume = am.getStreamVolume(AudioManager.STREAM_MUSIC);
            r.maxMediaVolume = am.getStreamMaxVolume(AudioManager.STREAM_MUSIC);
            AudioDeviceInfo[] outs = am.getDevices(AudioManager.GET_DEVICES_OUTPUTS);
            for (AudioDeviceInfo d : outs) {
                int t = d.getType();
                if (t == AudioDeviceInfo.TYPE_WIRED_HEADSET
                        || t == AudioDeviceInfo.TYPE_WIRED_HEADPHONES
                        || t == AudioDeviceInfo.TYPE_BLUETOOTH_A2DP
                        || t == AudioDeviceInfo.TYPE_BLUETOOTH_SCO
                        || t == AudioDeviceInfo.TYPE_USB_HEADSET
                        || t == AudioDeviceInfo.TYPE_BLE_HEADSET) {
                    r.headphonesConnected = true;
                    r.headphoneName = String.valueOf(d.getProductName());
                    break;
                }
            }
        }
        return r;
    }

    /**
     * Plays one frame while recording, decodes it again, and suggests a volume at which the microphone does not clip.
     */
    public static CalibrationResult runCalibration(Context ctx, int band) {
        CalibrationResult res = new CalibrationResult();
        if (ctx.checkSelfPermission(Manifest.permission.RECORD_AUDIO) != PackageManager.PERMISSION_GRANTED) {
            res.ok = false;
            res.message = "請先允許使用麥克風";
            res.recommendedTxScale = AcousticEngineService.DEFAULT_TX_SCALE;
            return res;
        }
        int sr = AcousticModemJni.SAMPLE_RATE;
        int minRec = AudioRecord.getMinBufferSize(sr, AudioFormat.CHANNEL_IN_MONO, AudioFormat.ENCODING_PCM_16BIT);
        int src = MediaRecorder.AudioSource.UNPROCESSED;
        AudioRecord rec = null;
        AudioTrack trk = null;
        try {
            rec = new AudioRecord(src, sr, AudioFormat.CHANNEL_IN_MONO, AudioFormat.ENCODING_PCM_16BIT, Math.max(minRec, sr / 2));
            if (rec.getState() != AudioRecord.STATE_INITIALIZED) {
                rec.release();
                rec = new AudioRecord(MediaRecorder.AudioSource.VOICE_RECOGNITION, sr,
                        AudioFormat.CHANNEL_IN_MONO, AudioFormat.ENCODING_PCM_16BIT, Math.max(minRec, sr / 2));
            }
            byte[] probePayload = new byte[] { (byte) 0xA1, 0x12, 0x34, 0x56, 0x78, 0x02 };
            float[] wave = AcousticModemJni.nativeEncode(band, probePayload);
            float testScale = AcousticEngineService.DEFAULT_TX_SCALE;
            short[] txPcm = new short[wave.length + 1920];
            for (int i = 0; i < wave.length; i++) {
                float s = Math.max(-0.92f, Math.min(0.92f, wave[i] * testScale));
                txPcm[i] = (short) Math.round(s * 32767.0f);
            }

            AudioAttributes attrs = new AudioAttributes.Builder()
                    .setUsage(AudioAttributes.USAGE_MEDIA)
                    .setContentType(AudioAttributes.CONTENT_TYPE_SONIFICATION)
                    .build();
            AudioFormat fmt = new AudioFormat.Builder()
                    .setSampleRate(sr)
                    .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                    .setChannelMask(AudioFormat.CHANNEL_OUT_MONO)
                    .build();
            int minTrk = AudioTrack.getMinBufferSize(sr, AudioFormat.CHANNEL_OUT_MONO, AudioFormat.ENCODING_PCM_16BIT);
            trk = new AudioTrack.Builder()
                    .setAudioAttributes(attrs)
                    .setAudioFormat(fmt)
                    .setBufferSizeInBytes(Math.max(minTrk, txPcm.length * 2))
                    .setTransferMode(AudioTrack.MODE_STREAM)
                    .build();

            int totalSamples = sr; // 1.0 sec capture
            short[] cap = new short[totalSamples];
            rec.startRecording();
            // Capture 250ms ambient noise first
            int pos = 0;
            int noiseSamples = sr / 4;
            while (pos < noiseSamples) {
                int n = rec.read(cap, pos, Math.min(960, noiseSamples - pos));
                if (n <= 0) break;
                pos += n;
            }
            // Start playback of probe packet in background while continuing to record
            final AudioTrack playTrk = trk;
            Thread pt = new Thread(() -> {
                playTrk.play();
                playTrk.write(txPcm, 0, txPcm.length);
            });
            pt.start();
            while (pos < totalSamples) {
                int n = rec.read(cap, pos, Math.min(960, totalSamples - pos));
                if (n <= 0) break;
                pos += n;
            }
            pt.join(1000);

            // Compute noise RMS (skip first 50ms startup transient) & self-bleed peak
            double nSum = 0.0;
            int nCnt = 0;
            float[] rxF = new float[pos];
            for (int i = 0; i < pos; i++) rxF[i] = cap[i] / 32768.0f;
            for (int i = sr / 20; i < Math.min(pos, noiseSamples); i++) {
                nSum += rxF[i] * rxF[i];
                nCnt++;
            }
            res.noiseRms = (float) Math.sqrt(nSum / Math.max(1, nCnt));

            float pk = 0f;
            for (int i = noiseSamples; i < pos; i++) {
                float a = Math.abs(rxF[i]);
                if (a > pk) pk = a;
            }
            res.selfBleedPeak = pk;

            // Decode our own probe burst from the mic recording!
            res.loopbackSnrDb = AcousticModemJni.nativeFind(band, rxF, probePayload);
            res.loopbackDecoded = !Float.isNaN(res.loopbackSnrDb);

            // Pick recommended txScale: a self-bleed peak of ~0.45 is loud but keeps the microphone from clipping
            float recScale;
            if (pk < 0.005f) {
                recScale = 0.12f; // probably muted or very quiet
            } else {
                recScale = testScale * (0.45f / pk);
                recScale = Math.max(0.055f, Math.min(0.22f, recScale));
            }
            res.recommendedTxScale = Math.round(recScale * 1000f) / 1000f;
            res.ok = res.loopbackDecoded;
            if (pk < 0.005f) {
                res.message = "⚠ 麥克風幾乎沒收到喇叭聲：請調高媒體音量、拔掉耳機";
            } else if (res.loopbackDecoded) {
                res.message = String.format("✓ 喇叭和麥克風正常（清晰度 %.0f dB，音量係數 %.3f）", res.loopbackSnrDb, res.recommendedTxScale);
            } else {
                res.message = "⚠ 有聲音但解不出來：周圍太吵，或手機的音效增強功能（等化器、Dolby）改變了聲音，關掉再試";
            }
            return res;
        } catch (Throwable t) {
            res.ok = false;
            res.recommendedTxScale = AcousticEngineService.DEFAULT_TX_SCALE;
            res.message = "測試失敗：" + t.getMessage();
            return res;
        } finally {
            if (rec != null) try { rec.stop(); rec.release(); } catch (Throwable ignored) {}
            if (trk != null) try { trk.stop(); trk.release(); } catch (Throwable ignored) {}
        }
    }
}
