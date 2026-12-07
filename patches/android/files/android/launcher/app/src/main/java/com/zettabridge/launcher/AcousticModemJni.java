package com.zettabridge.launcher;

/** The modem engine in libacoustic_modem.so (modem/android_engine.cpp): audio, PHY v4 and the UDP link to the local server. */
public final class AcousticModemJni {
    public static final int BAND_A = 0; // P1 transmits here: 8.2-9.9 + 12.5-14.2 kHz
    public static final int BAND_B = 1; // P2 transmits here: 10.4-12.0 + 14.7-16.4 kHz
    public static final int SAMPLE_RATE = 48000;

    static {
        System.loadLibrary("acoustic_modem");
    }

    private AcousticModemJni() {}

    public static native boolean nativeStart(int role, float gain, int listenPort, int serverPort);
    public static native void nativeStop();
    public static native void nativeSetGain(float gain);
    /** tx, rx, sync, snr, last type (negative = sent), lost input blocks, output glitches, restarts, worst decode ms, output latency ms, mic peak of the last second (-1 = not yet); null when stopped */
    public static native float[] nativeStats();
    public static native float[] nativeEncode(int band, byte[] payload);
    /** SNR in dB with which the payload is found in a recording, NaN if it is not there */
    public static native float nativeFind(int band, float[] recording, byte[] payload);

    public static String typeName(int type) {
        switch (type) {
            case 1: return "配對";
            case 2: return "出牌";
            case 3: return "確認";
            case 4: return "表情";
            case 5: return "同步";
            case 6: return "開戰";
            default: return "—";
        }
    }
}
