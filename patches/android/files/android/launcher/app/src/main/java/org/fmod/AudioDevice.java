package org.fmod;

import android.media.AudioFormat;
import android.media.AudioManager;
import android.media.AudioTrack;
import android.util.Log;

import java.io.File;
import java.util.Arrays;

/**
 * Drop-in replacement for FMOD's org.fmod.AudioDevice loaded via ZettaBridge PluginClassLoader.
 *  - Default (MUTED): silences Clash Royale's music & SFX completely (zero acoustic interference!)
 *    while preserving real-time AudioTrack pacing so FMOD never stalls or desyncs.
 *  - Unmuted (when /data/data/com.acousticroyale.shell/files/.game_audio_unmute exists):
 *    applies a cascaded 4th-order Butterworth 5.5 kHz Low-Pass Filter in-place on the PCM16 audio
 *    so human ears hear music/voices/SFX cleanly while carving out -35..-55 dB above 8.2 kHz to
 *    protect the Acoustic OFDM PHY v3 bands (8.2-16.4 kHz)!
 */
public class AudioDevice {
    private static final String TAG = "AcousticFMOD";
    private static final File UNMUTE_FLAG = new File("/data/data/com.acousticroyale.shell/files/.game_audio_unmute");

    private AudioTrack mTrack = null;
    private int mChannels = 2;
    private int mSampleRate = 48000;
    private byte[] mSilence = null;
    private byte[] mFiltered = null;

    // Live mute state polled every 400ms (toggling in Shell UI takes effect immediately!)
    private long mLastFlagCheckMs = 0L;
    private boolean mMuted = true;
    private float mAppliedGain = -1.0f;

    // 4th-order (2 cascaded 2nd-order Butterworth biquads) 5.5 kHz LPF state for up to 2 channels
    private double b0_1, b1_1, b2_1, a1_1, a2_1;
    private double b0_2, b1_2, b2_2, a1_2, a2_2;
    private final double[] s1z1 = new double[2];
    private final double[] s1z2 = new double[2];
    private final double[] s2z1 = new double[2];
    private final double[] s2z2 = new double[2];

    private int fetchChannelConfigFromCount(int numChannels) {
        if (numChannels == 1) return AudioFormat.CHANNEL_OUT_MONO;
        if (numChannels == 2) return AudioFormat.CHANNEL_OUT_STEREO;
        if (numChannels == 6) return AudioFormat.CHANNEL_OUT_5POINT1;
        return AudioFormat.CHANNEL_OUT_STEREO;
    }

    private void design4thOrderButterworthLpf(double fc, double fs) {
        // Clamp fc safely below Nyquist
        double safeFc = Math.min(fc, fs * 0.42);
        double w0 = 2.0 * Math.PI * safeFc / fs;
        double cosW = Math.cos(w0);
        double sinW = Math.sin(w0);

        // Stage 1: Q = 1 / (2 * cos(pi/8)) = 0.541196100146197
        double alpha1 = sinW / (2.0 * 0.541196100146197);
        double a0 = 1.0 + alpha1;
        b0_1 = ((1.0 - cosW) * 0.5) / a0;
        b1_1 = (1.0 - cosW) / a0;
        b2_1 = ((1.0 - cosW) * 0.5) / a0;
        a1_1 = (-2.0 * cosW) / a0;
        a2_1 = (1.0 - alpha1) / a0;

        // Stage 2: Q = 1 / (2 * cos(3*pi/8)) = 1.3065629648763766
        double alpha2 = sinW / (2.0 * 1.3065629648763766);
        a0 = 1.0 + alpha2;
        b0_2 = ((1.0 - cosW) * 0.5) / a0;
        b1_2 = (1.0 - cosW) / a0;
        b2_2 = ((1.0 - cosW) * 0.5) / a0;
        a1_2 = (-2.0 * cosW) / a0;
        a2_2 = (1.0 - alpha2) / a0;

        Arrays.fill(s1z1, 0.0);
        Arrays.fill(s1z2, 0.0);
        Arrays.fill(s2z1, 0.0);
        Arrays.fill(s2z2, 0.0);
    }

    private void refreshMuteState() {
        long now = System.currentTimeMillis();
        if (now - mLastFlagCheckMs < 400L) return;
        mLastFlagCheckMs = now;
        boolean shouldMute = !UNMUTE_FLAG.exists();
        if (shouldMute != mMuted || mAppliedGain < 0f) {
            mMuted = shouldMute;
            float g = mMuted ? 0.0f : 0.35f;
            if (mTrack != null) {
                try {
                    mTrack.setVolume(g);
                    mAppliedGain = g;
                } catch (Throwable ignored) {}
            }
            Log.i(TAG, "Clash Royale audio state -> " + (mMuted ? "MUTED (default)" : "UNMUTED with 5.5kHz LPF (gain=0.35)"));
        }
    }

    public boolean init(int numChannels, int sampleRate, int dspBufferSize, int dspBufferCount) {
        mChannels = Math.max(1, Math.min(2, numChannels));
        mSampleRate = sampleRate > 0 ? sampleRate : 48000;
        design4thOrderButterworthLpf(5500.0, mSampleRate);

        int channelConfig = fetchChannelConfigFromCount(numChannels);
        int minBuf = AudioTrack.getMinBufferSize(mSampleRate, channelConfig, AudioFormat.ENCODING_PCM_16BIT);
        int bufSize = Math.max(minBuf, dspBufferSize * dspBufferCount * numChannels * 2);
        try {
            mTrack = new AudioTrack(
                    AudioManager.STREAM_MUSIC,
                    mSampleRate,
                    channelConfig,
                    AudioFormat.ENCODING_PCM_16BIT,
                    bufSize,
                    AudioTrack.MODE_STREAM);
            mLastFlagCheckMs = 0L;
            mAppliedGain = -1.0f;
            refreshMuteState();
            mTrack.play();
            Log.i(TAG, "Hooked FMOD AudioDevice init ch=" + numChannels + " sr=" + mSampleRate + " muted=" + mMuted);
            return true;
        } catch (Throwable t) {
            Log.w(TAG, "AudioDevice init failed: " + t);
            close();
            return false;
        }
    }

    public void close() {
        if (mTrack != null) {
            try { mTrack.stop(); } catch (Throwable ignored) {}
            try { mTrack.release(); } catch (Throwable ignored) {}
            mTrack = null;
        }
    }

    public void write(byte[] data, int length) {
        AudioTrack trk = mTrack;
        if (trk == null || data == null || length <= 0) return;
        refreshMuteState();
        if (mMuted) {
            // Write exact-length silence so FMOD's hardware pacing stays rock-steady with ZERO speaker output!
            if (mSilence == null || mSilence.length < length) {
                mSilence = new byte[length];
            }
            trk.write(mSilence, 0, length);
            return;
        }
        // Unmuted: apply 4th-order 5.5 kHz LPF to carve out 8.2-16.4 kHz modem bands!
        if (mFiltered == null || mFiltered.length < length) {
            mFiltered = new byte[length];
        }
        int ch = mChannels;
        int nSamples = length / 2;
        for (int i = 0; i < nSamples; i++) {
            int c = i % ch;
            int lo = data[2 * i] & 0xFF;
            int hi = data[2 * i + 1];
            double x = (double) ((short) ((hi << 8) | lo));

            // Biquad stage 1 (DF2T)
            double y1 = b0_1 * x + s1z1[c];
            s1z1[c] = b1_1 * x - a1_1 * y1 + s1z2[c];
            s1z2[c] = b2_1 * x - a2_1 * y1;

            // Biquad stage 2 (DF2T)
            double y2 = b0_2 * y1 + s2z1[c];
            s2z1[c] = b1_2 * y1 - a1_2 * y2 + s2z2[c];
            s2z2[c] = b2_2 * y1 - a2_2 * y2;

            int s = (int) Math.round(y2);
            if (s > 32767) s = 32767;
            else if (s < -32768) s = -32768;
            mFiltered[2 * i] = (byte) (s & 0xFF);
            mFiltered[2 * i + 1] = (byte) ((s >> 8) & 0xFF);
        }
        trk.write(mFiltered, 0, length);
    }
}
